// Build with -include tests/standalone.h. See tests/README.md.
#include "calc_basic.h"
#include "calc_iat.h"
#include "calc_window.h"
#include "calc_sequence.h"
#include "calc_burst.h"
#include "calc_freq_domain.h"
#include <iostream>
#include <iomanip>
#include <sstream>

ti_feature_config_t g_feat_config;
ti_feature_config_t* feat_config_get() { return &g_feat_config; }

// Content analysis is independent of length collection and requires zlib.
double calc_byte_entropy(unsigned char*, int) { abort(); }
double calc_markov_entropy(unsigned char*, int) { abort(); }
double calc_compression_ratio(unsigned char*, int) { abort(); }
int payload_looks_like_tls(unsigned char*, int) { abort(); }
int payload_looks_like_http(unsigned char*, int) { abort(); }
int payload_looks_like_ssh(unsigned char*, int) { abort(); }
int payload_looks_like_json(unsigned char*, int) { abort(); }
int payload_looks_like_xml(unsigned char*, int) { abort(); }

struct Packet {
    unsigned long long ts;
    unsigned len, payload;
    int dir;
};

static void configure(unsigned limit, bool online)
{
    auto& c = g_feat_config;
    c = {};
    c.max_seq_len = limit;
    c.run_mode = online;
    c.enable_basic = c.enable_basic_pkt_length = c.enable_basic_payload_dir = 1;
    c.enable_basic_first_n = 1;
    c.first_n_packets = 900;
    c.enable_iat = c.enable_iat_stats = c.enable_iat_fwd_bwd = c.enable_iat_response = 1;
    c.enable_sequence = c.enable_raw_sequences = c.enable_chunk_sequences = c.enable_rate_sequences = 1;
    c.enable_window = c.enable_window_pkt = c.enable_window_byte = 1;
    c.enable_burst = 1;
    c.burst_iat_threshold_us = 1500;
    c.window_size_ms = 1;
    c.enable_payload = c.enable_payload_size = 1;
    feat_config_resolve_dependencies(c);
}

static void feed(flow_feature_state_t& s, const Packet& p)
{
    assert(flow_state_collect_packet(&s, p.dir, p.len, 20, 20, p.payload, p.ts) == 0);
    if (p.payload && g_feat_config.enable_payload_size) calc_payload_stats(&s, NULL, p.payload);
}

static void near(double x, double y)
{
    if (!(std::abs(x-y) < 1e-7 * (1 + std::abs(y)))) {
        fprintf(stderr, "got %.14g expected %.14g\n", x, y);
        abort();
    }
}

static void check_long_fields(const cJSON& out)
{
    unsigned fields = 0;
    const auto check_group = [&](std::string prefix, std::initializer_list<const char*> names) {
        for (const char* name : names) {
            assert(std::isfinite(out.numbers.at(prefix + name)));
            ++fields;
        }
    };
    for (std::string d : {"fwd_", "bwd_"}) {
        check_group(d + "payload_", {"skew", "kurt", "median", "q1", "q3"});
        check_group(d + "packet_length_", {"mean", "std", "min", "max", "cv", "skew", "kurt", "median", "q1", "q3"});
        check_group(d + "iat_", {"median", "q1", "q3"});
    }
    for (std::string prefix : {"response_delay_", "iat_sequence_", "log_iat_sequence_"})
        check_group(prefix, {"mean", "std", "min", "max", "skew", "kurt", "median", "q1", "q3"});
    check_group("iat_", {"median", "q1", "q3", "entropy", "autocorr_lag_1", "autocorr_lag_2",
                        "autocorr_lag_3", "autocorr_lag_4", "autocorr_lag_5"});
    check_group("", {"interval_ratio_mean", "is_interactive_session"});
    assert(fields == 74);
}

static void check(const std::vector<Packet>& packets, unsigned limit, bool online, bool replay = false)
{
    configure(limit, online);
    if (online && !limit) limit = 5000;
    unsigned count = (unsigned)packets.size();
    unsigned kept = !limit ? count : std::min(limit, count);
    flow_feature_state_t s;
    assert(flow_state_init(&s) == 0);
    unsigned forward = 0, reverse = 0, responses = 0, payloads = 0;
    bool request = false;
    double logs = 0, full = 0;
    std::ostringstream expected_lengths;
    for (unsigned i = 0; i < count; ++i) {
        const Packet& p = packets[i];
        feed(s, p);
        if (p.dir == DIR_FWD) full += p.len;
        if (i >= kept) continue;
        if (p.dir == DIR_FWD) {
            ++forward;
            request = true;
        } else {
            ++reverse;
            if (request) ++responses;
            request = false;
        }
        if (p.payload) ++payloads;
        if (i) {
            expected_lengths << ",";
            if (p.ts > packets[i-1].ts) logs += log1p(double(p.ts - packets[i-1].ts));
        }
        expected_lengths << p.len;
    }
    assert(s.total_packets == count && s.sequence_packets == kept);
    assert(s.sequence_truncated == (kept < count));
    assert(s.pkt_len_seq.count == kept && s.iat_seq.count == kept - 1);
    assert(s.fwd_pkt_len_count == forward && s.bwd_pkt_len_count == reverse);
    assert(s.fwd_iat_count == (forward ? forward - 1 : 0));
    assert(s.bwd_iat_count == (reverse ? reverse - 1 : 0));
    assert(s.resp_delay_count == responses && s.payload_size_seq.count == payloads);
    assert(s.first_n_count == std::min(900u, kept));
    assert(s.fwd_payload_count + s.bwd_payload_count == payloads);
    unsigned fi = 0, bi = 0;
    for (unsigned i = 0; i < kept; ++i) {
        const auto& p = packets[i];
        assert(*(unsigned*)circular_buffer_get(&s.pkt_len_seq, i) == p.len);
        assert(*(unsigned long long*)circular_buffer_get(&s.ts_seq, i) == p.ts);
        assert((p.dir == DIR_FWD ? s.fwd_pkt_lens[fi++] : s.bwd_pkt_lens[bi++]) == p.len);
    }
    cJSON output;
    calc_derived_basic(&s, &output);
    calc_derived_iat(&s, &output);
    calc_derived_window(&s, &output);
    calc_burst_statistics(&s, &output);
    calc_derived_sequence(&s, &output);
    auto& n = output.numbers;
    assert(output.strings.at("packet_length_seq") == expected_lengths.str());
    if (s.fwd_packets) near(n.at("fwd_packet_length_mean"), full/s.fwd_packets);
    if (kept > 1) near(n.at("log_iat_sequence_mean"), logs/(kept-1));
    if (forward > 513 && reverse > 513 && responses > 512 &&
        s.fwd_payload_count && s.bwd_payload_count) check_long_fields(output);
    if (!replay) {
        assert(s.num_windows == kept);
        near(n.at("window_packet_count_mean"), 1);
        near(n.at("fwd_packet_length_median"), 100 + (double)forward - 1);
        near(n.at("fwd_payload_median"), 60 + (double)forward - 1);
        if (forward > 1) near(n.at("fwd_iat_median"), 3000);
        if (reverse > 1) near(n.at("bwd_iat_median"), 3000);
        if (responses) near(n.at("response_delay_mean"), 1);
        if (kept > 3) assert(n.at("iat_entropy") > 0);
        assert(s.burst_count == kept/2);
        if (kept >= 5000) {
            near(n.at("iat_sequence_max"), 2000);
            near(n.at("iat_sequence_min"), 1000);
            near(n.at("response_delay_q3"), 1);
            near(n.at("first_n_packets_length_median"), 549.5);
            near(n.at("bwd_packet_length_skew"), 0);
        }
    } else {
        std::cout << std::setprecision(17) << "packets=" << count << " kept=" << kept << " iat=" << s.iat_seq.count
                  << " fwd=" << forward << " bwd=" << reverse << " responses=" << responses
                  << " windows=" << s.num_windows << " iat_median=" << n.at("iat_median") << "\n";
    }
    flow_state_destroy(&s);
}

static void check_moments()
{
    running_stats_t stats;
    running_stats_init(&stats);
    const double sample[] = {0, 1, 3, 5, 11};
    for (double x : sample) running_stats_update(&stats, x);
    double m2 = 0, m3 = 0, m4 = 0;
    for (double x : sample) {
        m2 += pow(x - 4, 2);
        m3 += pow(x - 4, 3);
        m4 += pow(x - 4, 4);
    }
    near(stats.mean, 4);
    near(stats.M2, m2);
    near(stats.M3, m3);
    near(stats.M4, m4);
}

static void check_fft()
{
    for (unsigned n : {3u, 16u, 29u, 100000u}) {
        std::vector<unsigned> input(n);
        double sum = 0;
        for (unsigned i = 0; i < n; ++i) sum += input[i] = (7*i+1)%13;
        fft_result_t result;
        assert(fft_compute(input.data(), n, &result) == 0);
        near(result.magnitudes[0], sum);
        for (int k = 1; k < std::min(12, result.n); ++k) {
            double re = 0, im = 0;
            for (unsigned i = 0; i < n; ++i) {
                const double angle = -acos(-1.)*k*i/result.n;
                re += input[i]*cos(angle);
                im += input[i]*sin(angle);
            }
            near(result.magnitudes[k], hypot(re, im));
        }
        fft_result_destroy(&result);
    }
}

static void check_sequence_only(const std::vector<Packet>& packets)
{
    auto& c = g_feat_config;
    c = {};
    c.enable_sequence = c.enable_raw_sequences = c.enable_chunk_sequences = c.enable_rate_sequences = 1;
    feat_config_resolve_dependencies(c);
    flow_feature_state_t s;
    assert(flow_state_init(&s) == 0);
    for (unsigned i = 0; i < 10001; ++i) feed(s, packets[i]);
    assert(s.sequence_packets == 10001 && s.iat_seq.count == 10000);
    assert(!s.window_ids && !s.resp_delays && !s.fwd_pkt_lens && !s.first_n_lens && !s.burst_sizes);
    cJSON out;
    calc_derived_sequence(&s, &out);
    assert(out.strings.at("packet_length_seq").find("100,101,102,") == 0);
    assert(out.strings.at("packet_iat_seq").find("1000,2000,1000,") == 0);
    assert(out.strings.at("l2l3l4pl_iat").find("0/20/20/60/0,0/20/20/61/1000,") == 0);
    flow_state_destroy(&s);
}

static void check_sparse_windows()
{
    configure(4, true);
    flow_feature_state_t s;
    assert(flow_state_init(&s) == 0);
    feed(s, {1000, 100, 60, DIR_FWD});
    feed(s, {3600001000ULL, 200, 160, DIR_BWD});
    feed(s, {500, 300, 260, DIR_FWD});
    feed(s, {3600001000ULL, 400, 360, DIR_BWD});
    assert(s.num_windows == 2 && s.window_pkt_counts[0] == 2 && s.window_pkt_counts[1] == 2);
    assert(s.window_byte_counts[0] == 400 && s.window_byte_counts[1] == 600);
    assert(!s.sequence_truncated && s.bwd_iats[0] == 0);
    cJSON out;
    calc_derived_sequence(&s, &out);
    assert(s.rate_sequence_truncated && out.numbers.at("uplink_rate_seq_len") == 4);
    assert(out.strings.at("downlink_rate_seq") == "0,0,0,0");
    flow_state_destroy(&s);
}

int main(int argc, char**)
{
    std::vector<Packet> packets;
    if (argc > 1) {
        Packet p;
        while (std::cin >> p.ts >> p.len >> p.payload >> p.dir) packets.push_back(p);
        assert(!packets.empty());
        check(packets, 0, false, true);
        check(packets, 0, true, true);
        return 0;
    }
    unsigned long long ts = 0;
    for (unsigned n : {1u, 2u, 63u, 64u, 65u, 256u, 257u, 511u, 512u, 513u, 514u, 1001u,
                       1028u, 4999u, 5000u, 5001u, 10000u, 10001u, 100000u}) {
        for (unsigned i = packets.size(); i < n; ++i) {
            if (i) ts += i%2 ? 1000 : 2000;
            packets.push_back({ts, 100+i, 60+i, i%2 ? DIR_BWD : DIR_FWD});
        }
        check(packets, 0, false);
    }
    for (unsigned limit : {0u, 1u, 17u, 513u, 3001u, 5000u, 7001u}) check(packets, limit, true);
    check(packets, 513, false);
    check(packets, 100000, false);
    check_moments();
    check_fft();
    check_sequence_only(packets);
    check_sparse_windows();
    g_feat_config = {};
    flow_feature_state_t s;
    assert(flow_state_init(&s) == 0);
    feed(s, packets[0]);
    assert(!s.sequence_bytes && !s.resp_delays && !s.first_n_lens);
    flow_state_destroy(&s);
    puts("Long-flow tests passed");
}
