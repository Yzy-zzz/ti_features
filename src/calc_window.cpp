#include "calc_window.h"
#include "feature_config.h"
#include "utils/scratch_buffer.h"

// 下游只统计非空窗口。每个非空窗口至少有一个包，因此最多需要 sequence_capacity 项。
// 常见的有序输入只访问最后一个窗口，时间戳回退时再查找已存在的窗口。
void calc_window_update(flow_feature_state_t* state,
                        unsigned int pkt_len,
                        unsigned long long ts_us)
{
    if (!state->window_size_ms || state->sequence_truncated) return;
    if (!state->num_windows) state->window_start_us = ts_us;
    const unsigned long long elapsed = ts_us >= state->window_start_us ?
        ts_us - state->window_start_us : 0;
    const unsigned long long id = elapsed / (state->window_size_ms * 1000ULL);
    unsigned int i = state->num_windows;
    if (i && id <= state->max_window_id) {
        while (i && state->window_ids[i - 1] != id) --i;
        i = i ? i - 1 : state->num_windows;
    }
    if (i == state->num_windows) {
        if (id > state->max_window_id) state->max_window_id = id;
        state->window_ids[i] = id;
        state->window_pkt_counts[i] = 0;
        state->window_byte_counts[i] = 0;
        ++state->num_windows;
    }
    ++state->window_pkt_counts[i];
    state->window_byte_counts[i] += pkt_len;
    state->window_bitrate[i] = state->window_byte_counts[i] * 8000.0 / state->window_size_ms;
}

void calc_derived_window(flow_feature_state_t* state, cJSON* output)
{
    const ti_feature_config_t* cfg = feat_config_get();
    const unsigned int count = state->num_windows;
    if (!count || (!cfg->enable_window_pkt && !cfg->enable_window_byte)) return;
    FeatureScratch scratch(count);
    if (cfg->enable_window_pkt)
        add_sorted_statistics(output, "window_packet_count",
            scratch.sorted(state->window_pkt_counts, count), count);
    if (cfg->enable_window_byte)
        add_sorted_statistics(output, "window_byte_count",
            scratch.sorted(state->window_byte_counts, count), count);
}
