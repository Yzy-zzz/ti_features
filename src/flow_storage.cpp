#include "feat_state.h"
#include "calc_basic.h"
#include "calc_burst.h"
#include "calc_iat.h"
#include "calc_window.h"

// 只为启用的特征及其依赖分配空间。每个数组最多每包追加一次。
static void layout_sequences(FlowLayout& pool, flow_feature_state_t* s,
                             const ti_feature_config_t& cfg, unsigned int n)
{
    if (s->first_n_capacity)
        pool.array(s->first_n_lens, s->first_n_capacity, s->first_n_count);
    if (cfg.need_fwd_bwd_pkt_lens) {
        pool.array(s->fwd_pkt_lens, n, s->fwd_pkt_len_count);
        pool.array(s->bwd_pkt_lens, n, s->bwd_pkt_len_count);
    }
    if (cfg.need_fwd_bwd_iats) {
        pool.array(s->fwd_iats, n, s->fwd_iat_count);
        pool.array(s->bwd_iats, n, s->bwd_iat_count);
    }
    if (cfg.need_payload_dir) {
        pool.array(s->fwd_payload_sizes, n, s->fwd_payload_count);
        pool.array(s->bwd_payload_sizes, n, s->bwd_payload_count);
    }
    if (cfg.need_window_update) {
        pool.array(s->window_ids, n, s->num_windows);
        pool.array(s->window_pkt_counts, n, s->num_windows);
        pool.array(s->window_byte_counts, n, s->num_windows);
        pool.array(s->window_bitrate, n, s->num_windows);
    }
    if (cfg.enable_burst) {
        pool.array(s->burst_sizes, n, s->burst_count);
        pool.array(s->burst_durations, n, s->burst_count);
        pool.array(s->burst_intervals, n, s->burst_count ? s->burst_count - 1 : 0);
        pool.array(s->burst_packet_counts, n, s->burst_count);
    }
    if (cfg.enable_iat && cfg.enable_iat_response)
        pool.array(s->resp_delays, n, s->resp_delay_count);

    if (cfg.need_pkt_len_seq) pool.sequence<unsigned int>(s->pkt_len_seq, n);
    if (cfg.need_iat_seq) pool.sequence<unsigned long long>(s->iat_seq, n);
    if (cfg.need_dir_seq) pool.sequence<signed char>(s->dir_seq, n);
    if (cfg.need_ts_seq) pool.sequence<unsigned long long>(s->ts_seq, n);
    if (cfg.enable_protocol && cfg.enable_protocol_tcp_window) pool.sequence<unsigned int>(s->tcp_window_seq, n);
    if (cfg.enable_protocol && cfg.enable_protocol_udp) pool.sequence<unsigned int>(s->udp_len_seq, n);
    if (cfg.enable_protocol && cfg.enable_protocol_ip) {
        pool.sequence<unsigned int>(s->ip_ttl_seq, n);
        pool.sequence<unsigned int>(s->ip_tos_seq, n);
    }
    if (cfg.enable_payload && cfg.enable_payload_size) {
        pool.sequence<unsigned int>(s->payload_size_seq, n);
        pool.sequence<unsigned int>(s->payload_size_diff_seq, n);
    }
    if (cfg.need_l3_l4_payload_seq) {
        pool.sequence<unsigned int>(s->l3_len_seq, n);
        pool.sequence<unsigned int>(s->l4_len_seq, n);
        pool.sequence<unsigned int>(s->payload_len_seq, n);
    }
}

static int flow_state_begin_packet(flow_feature_state_t* state)
{
    if (state->sequence_limit && state->sequence_packets >= state->sequence_limit) {
        state->sequence_truncated = 1;
        return 0;
    }
    if (state->sequence_packets == state->sequence_capacity) {
        const unsigned int next = next_sequence_capacity(state->sequence_capacity, state->sequence_limit);
        if (next <= state->sequence_capacity) return -1;
        const ti_feature_config_t& cfg = *feat_config_get();
        FlowLayout layout;
        layout_sequences(layout, state, cfg, next);
        if (layout.bytes() == SIZE_MAX) return -1;
        if (layout.bytes()) {
            unsigned char* data = static_cast<unsigned char*>(malloc(layout.bytes()));
            if (!data) return -1;
            FlowLayout storage(data);
            layout_sequences(storage, state, cfg, next);
            free(state->sequence_data);
            state->sequence_data = data;
            state->sequence_bytes = storage.bytes();
        }
        state->sequence_capacity = next;
    }
    ++state->sequence_packets;
    return 0;
}

int flow_state_collect_packet(flow_feature_state_t* state, int direction, unsigned int pkt_len,
                              unsigned int l3_len, unsigned int l4_len, unsigned int payload_len,
                              unsigned long long ts_us)
{
    if (flow_state_begin_packet(state) != 0) return -1;

    const ti_feature_config_t& cfg = *feat_config_get();
    state->last_pkt_us = ts_us;
    calc_basic_counters(state, direction, pkt_len, payload_len);
    calc_packet_length_stats(state, direction, pkt_len);
    const unsigned long long gap = state->total_packets > 1 && ts_us >= state->last_arrival_us ?
        ts_us - state->last_arrival_us : 0;
    calc_iat_update(state, ts_us, direction);

    if (state->sequence_truncated) return 0;
    const signed char dir = direction == DIR_FWD ? 1 : direction == DIR_BWD ? -1 : 0;
    if (cfg.need_dir_seq) flow_sequence_push(state, &state->dir_seq, &dir);
    if (cfg.need_ts_seq) flow_sequence_push(state, &state->ts_seq, &ts_us);
    if (cfg.need_l3_l4_payload_seq) {
        flow_sequence_push(state, &state->l3_len_seq, &l3_len);
        flow_sequence_push(state, &state->l4_len_seq, &l4_len);
        flow_sequence_push(state, &state->payload_len_seq, &payload_len);
    }
    if (cfg.enable_burst) calc_burst_update(state, pkt_len, gap, ts_us);
    if (cfg.enable_sequence && cfg.enable_sequence_stats) {
        const pkt_size_class curr = get_pkt_size_class(pkt_len);
        if (state->sequence_packets > 1)
            bigram_update(&state->bigram_stats, state->last_pkt_size_class, curr);
        state->last_pkt_size_class = curr;
    }
    if (cfg.enable_iat && cfg.enable_iat_response) calc_response_delay(state, ts_us, direction);
    if (cfg.need_window_update) calc_window_update(state, pkt_len, ts_us);
    return 0;
}

int flow_state_init(flow_feature_state_t* state)
{
    if (!state) return -1;

    memset(state, 0, sizeof(flow_feature_state_t));

    // 初始化运行统计
    running_stats_init(&state->pkt_len_stats);
    running_stats_init(&state->iat_stats);
    running_stats_init(&state->payload_size_stats);
    running_stats_init(&state->fwd_payload_stats);
    running_stats_init(&state->bwd_payload_stats);
    running_stats_init(&state->payload_byte_stats);
    running_stats_init(&state->ip_ttl_stats);
    running_stats_init(&state->ip_tos_stats);
    running_stats_init(&state->tcp_window_stats);
    running_stats_init(&state->udp_len_stats);
    running_stats_init(&state->payload_entropy_stats);
    running_stats_init(&state->payload_markov_entropy_stats);
    running_stats_init(&state->payload_compression_ratio_stats);
    running_stats_init(&state->payload_autocorr_lag1_stats);
    running_stats_init(&state->payload_size_diff_stats);

    // 初始化 payload mod 统计
    for (int i = 0; i < 8; i++) {
        running_stats_init(&state->payload_mod[i]);
    }

    // 初始化 payload 直方图
    memset(state->payload_byte_hist, 0, sizeof(state->payload_byte_hist));
    memset(state->payload_byte_hist_full, 0, sizeof(state->payload_byte_hist_full));

    // 初始化 Bigram 统计
    bigram_init(&state->bigram_stats);
    state->last_pkt_size_class = PKT_SIZE_SMALL;

    // 初始化方向统计
    running_stats_init(&state->fwd_pkt_len.fwd);
    running_stats_init(&state->fwd_pkt_len.bwd);
    running_stats_init(&state->bwd_pkt_len.fwd);
    running_stats_init(&state->bwd_pkt_len.bwd);
    running_stats_init(&state->fwd_iat.fwd);
    running_stats_init(&state->fwd_iat.bwd);
    running_stats_init(&state->bwd_iat.fwd);
    running_stats_init(&state->bwd_iat.bwd);

    const ti_feature_config_t* cfg = feat_config_get();
    state->window_size_ms = cfg->window_size_ms;
    state->sequence_limit = cfg->max_seq_len;
    if (cfg->need_first_n) {
        state->first_n_capacity = cfg->first_n_packets ? cfg->first_n_packets : DEFAULT_FIRST_N_PACKETS;
        if (state->first_n_capacity > MAX_FIRST_N_PACKETS)
            state->first_n_capacity = MAX_FIRST_N_PACKETS;
        if (state->sequence_limit && state->first_n_capacity > state->sequence_limit)
            state->first_n_capacity = state->sequence_limit;
    }
    return 0;
}

void flow_state_destroy(flow_feature_state_t* state)
{
    if (!state) return;
    free(state->sequence_data);
    if (state->output_json) cJSON_Delete(state->output_json);
    memset(state, 0, sizeof(*state));
}
