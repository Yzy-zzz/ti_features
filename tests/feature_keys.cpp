// Build with -include tests/standalone.h. See tests/README.md.
#include "calc_basic.h"
#include "calc_behavior.h"
#include "calc_burst.h"
#include "calc_freq_domain.h"
#include "calc_iat.h"
#include "calc_payload.h"
#include "calc_protocol.h"
#include "calc_sequence.h"
#include "calc_window.h"

ti_feature_config_t g_feat_config;
ti_feature_config_t* feat_config_get() { return &g_feat_config; }

static void configure()
{
    auto& c = g_feat_config;
    c = {};
    c.enable_basic = c.enable_basic_ratios = c.enable_basic_payload_dir = 1;
    c.enable_basic_first_n = c.enable_basic_pkt_length = 1;
    c.enable_iat = c.enable_iat_stats = c.enable_iat_fwd_bwd = c.enable_iat_active = c.enable_iat_response = 1;
    c.enable_burst = 1;
    c.enable_protocol = c.enable_protocol_tcp_flags = c.enable_protocol_tcp_window = 1;
    c.enable_protocol_ip = c.enable_protocol_udp = c.enable_protocol_port = 1;
    c.enable_payload = c.enable_payload_size = c.enable_payload_stats = 1;
    c.enable_payload_hist = c.enable_payload_content = c.enable_payload_magic = 1;
    c.enable_sequence = c.enable_sequence_stats = c.enable_raw_sequences = 1;
    c.enable_chunk_sequences = c.enable_rate_sequences = 1;
    c.enable_fft = c.enable_fft_global = c.enable_fft_fwd = c.enable_fft_bwd = 1;
    c.enable_behavior = c.enable_behavior_basic = c.enable_behavior_pattern = c.enable_behavior_bitrate = 1;
    c.enable_window = c.enable_window_pkt = c.enable_window_byte = 1;
    c.small_pkt_threshold = 64;
    c.large_pkt_threshold = 1200;
    c.window_size_ms = 1000;
    c.burst_iat_threshold_us = c.active_iat_threshold_us = 1000;
}

struct Sample {
    int dir;
    unsigned ts, payload;
};

static cJSON collect(stream_type type, std::initializer_list<Sample> packets, bool syn = false)
{
    feat_config_resolve_dependencies(g_feat_config);
    flow_feature_state_t state;
    assert(flow_state_init(&state) == 0);
    unsigned char bytes[16] = {};
    for (auto p : packets) {
        if (!state.total_packets) state.flow_start_us = p.ts;
        const unsigned l4 = type == TCP ? 20 : 8;
        assert(flow_state_collect_packet(&state, p.dir, 20 + l4 + p.payload, 20, l4, p.payload, p.ts) == 0);
        iphdr ip = {};
        ip.ttl = 64;
        calc_protocol_ip_update(&state, &ip);
        if (type == TCP) {
            tcphdr tcp = {};
            tcp.syn = syn && state.total_packets == 1;
            tcp.ack = !tcp.syn;
            calc_protocol_tcp_update(&state, &tcp, p.payload, 0, p.dir, 1, p.ts);
        } else {
            ++state.udp_packets;
            const unsigned len = p.payload + 8;
            running_stats_update(&state.udp_len_stats, len);
            flow_sequence_push(&state, &state.udp_len_seq, &len);
        }
        assert(p.payload <= sizeof(bytes));
        calc_payload_stats(&state, bytes, p.payload);
    }
    cJSON result;
    calc_derived_basic(&state, &result);
    calc_derived_iat(&state, &result);
    calc_burst_statistics(&state, &result);
    calc_derived_protocol(&state, &result);
    calc_derived_payload(&state, &result);
    calc_derived_sequence(&state, &result);
    calc_derived_fft(&state, &result);
    calc_derived_window(&state, &result);
    calc_derived_behavior(&state, &result);
    flow_state_destroy(&state);
    return result;
}

static void same_keys(const cJSON& reference, const cJSON& actual)
{
    assert(reference.numbers.size() == actual.numbers.size());
    assert(reference.strings.size() == actual.strings.size());
    for (const auto& kv : reference.numbers) {
        const double value = actual.numbers.at(kv.first);
        assert(std::isfinite(value) && std::abs(value) != 1e18);
    }
    for (const auto& kv : reference.strings) assert(actual.strings.count(kv.first));
}

int main()
{
    configure();
    const std::initializer_list<Sample> both = {
        {DIR_FWD, 100, 0}, {DIR_BWD, 200, 0}, {DIR_FWD, 300, 4}, {DIR_BWD, 400, 7}
    };
    const cJSON tcp = collect(TCP, both, true);
    const cJSON udp = collect(UDP, both);
    const cJSON ack = collect(TCP, {{DIR_FWD, 0, 0}});
    assert(tcp.numbers.size() + tcp.strings.size() == 502); // Excludes entry-point metadata and counters.
    same_keys(tcp, tcp);
    same_keys(tcp, collect(TCP, {}));
    same_keys(tcp, udp);
    same_keys(tcp, ack);
    same_keys(tcp, collect(UDP, {{DIR_BWD, 1, 3}}));
    same_keys(tcp, collect(TCP, {{DIR_UNKNOWN, 1, 0}}));
    for (std::string suffix : {"min", "max", "mean", "std", "skew", "kurt", "median", "q1", "q3"}) {
        assert(tcp.numbers.at("udp_length_" + suffix) == -1);
        assert(udp.numbers.at("tcp_window_" + suffix) == -1);
        assert(ack.numbers.at("payload_size_diff_" + suffix) == -1);
        assert(ack.numbers.at("response_delay_" + suffix) == -1);
    }
    assert(udp.numbers.at("udp_length_median") == 10);
    assert(tcp.numbers.at("tcp_window_q1") == 0);
    assert(tcp.numbers.at("tcp_connection_success_rate") == 0);
    assert(tcp.numbers.at("response_delay_mean") == 0.1);
    assert(tcp.numbers.at("payload_size_diff_q3") == 3);
    assert(tcp.numbers.at("top_1_bigram_ss_freq") == 1);
    assert(tcp.numbers.at("top_1_bigram_ll_freq") == 0);
    assert(ack.numbers.at("fwd_payload_mean") == 0);
    assert(ack.numbers.at("tcp_ack_only_ratio") == 1);
    assert(ack.strings.at("packet_iat_seq").empty());
    assert(ack.strings.at("flow_pattern") == "upload_heavy");
    for (const char* key : {"tcp_connection_success_rate", "bwd_payload_mean", "bwd_packet_length_cv",
            "fwd_iat_q3", "bwd_iat_q1", "active_time_ratio", "is_interactive_session", "avg_bitrate",
            "payload_printable_ratio", "payload_byte_min", "fwd_bwd_packet_ratio", "flow_asymmetry_ratio",
            "psd_peak", "all_fft_mag_1", "fwd_fft_freq_0_idx", "bwd_fft_magnitude_mean", "top_5_bigram_ll_freq"})
        assert(ack.numbers.at(key) == -1);

    const cJSON simultaneous = collect(UDP, {{DIR_FWD, 1, 1}, {DIR_BWD, 1, 1}});
    same_keys(tcp, simultaneous);
    assert(simultaneous.strings.at("packet_iat_seq") == "0");
    assert(simultaneous.numbers.at("response_delay_mean") == 0);
    assert(simultaneous.numbers.at("avg_throughput") == -1);
    assert(simultaneous.numbers.at("payload_size_diff_mean") == 0);

    auto& cfg = g_feat_config;
    cfg.max_seq_len = 1;
    const cJSON limited = collect(TCP, both);
    same_keys(tcp, limited);
    assert(limited.numbers.at("payload_size_mean") == 5.5);
    assert(limited.numbers.at("payload_size_median") == -1);
    assert(limited.numbers.at("bwd_packet_length_mean") > 0);
    assert(limited.numbers.at("bwd_packet_length_q3") == -1);
    assert(limited.numbers.at("response_delay_mean") == -1);

    cfg.window_size_ms = 0;
    const cJSON no_window = collect(TCP, both);
    same_keys(tcp, no_window);
    assert(no_window.numbers.at("peak_bitrate") == -1);
    assert(no_window.numbers.at("window_byte_count_min") == -1);
    cfg.enable_raw_sequences = cfg.enable_fft_bwd = cfg.enable_protocol_udp = cfg.enable_iat_response = 0;
    const cJSON reduced = collect(TCP, both);
    same_keys(reduced, collect(UDP, {{DIR_FWD, 0, 0}}));
    assert(!reduced.strings.count("packet_iat_seq"));
    assert(!reduced.numbers.count("udp_length_q3"));
    assert(!reduced.numbers.count("bwd_fft_mag_0"));
    assert(!reduced.numbers.count("response_delay_mean"));
    puts("Feature key tests passed");
}
