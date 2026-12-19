#include "calc_behavior.h"
#include "feature_config.h"
#include "utils/scratch_buffer.h"

// 判断是否为交互式会话
int is_interactive_session(double avg_response_delay_ms)
{
    ti_feature_config_t* cfg = feat_config_get();
    return (avg_response_delay_ms < cfg->interactive_threshold_ms) ? 1 : 0;
}

// 判断是否为大流量传输
int is_bulk_transfer(double throughput_kbps)
{
    ti_feature_config_t* cfg = feat_config_get();
    return (throughput_kbps > cfg->bulk_transfer_kbps) ? 1 : 0;
}

// 判断是否为短连接
int is_short_connection(double duration_s)
{
    ti_feature_config_t* cfg = feat_config_get();
    return (duration_s < cfg->short_conn_threshold_s) ? 1 : 0;
}

// 计算流不对称比
double calc_flow_asymmetry_ratio(unsigned long fwd_bytes,
                                  unsigned long bwd_bytes)
{
    if (bwd_bytes == 0) {
        return (fwd_bytes == 0) ? 1 : INFINITY;
    }
    return (double)fwd_bytes / bwd_bytes;
}

// 获取流模式字符串
const char* get_flow_pattern(double asymmetry_ratio)
{
    if (asymmetry_ratio < 0.5) {
        return "download_heavy";
    } else if (asymmetry_ratio > 2.0) {
        return "upload_heavy";
    } else if (asymmetry_ratio >= 0.8 && asymmetry_ratio <= 1.25) {
        return "balanced";
    } else {
        return "asymmetric";
    }
}

// 检测周期性（基于 FFT 主频占比）
int has_strong_periodicity(double dominant_freq_ratio)
{
    // 阈值：主频能量占比 > 0.5 认为有强周期性
    return (dominant_freq_ratio > 0.5) ? 1 : 0;
}

// 判断是否有规律间隔
int has_regular_intervals(double cv)
{
    // 变异系数 < 0.5 认为有规律
    return (cv < 0.5) ? 1 : 0;
}

// 计算行为派生特征
void calc_derived_behavior(flow_feature_state_t* state, cJSON* output)
{
    ti_feature_config_t* cfg = feat_config_get();

    // === enable_behavior_basic: 基础行为 (6 维) ===
    if (cfg->enable_behavior_basic) {
        const double duration_s = state->last_pkt_us >= state->flow_start_us ?
            (state->last_pkt_us - state->flow_start_us) / 1000000.0 : 0;
        const double throughput = duration_s ? state->total_bytes / duration_s / 1024 : MISSING_FEATURE;
        cJSON_AddNumberToObject(output, "flow_duration", duration_s);
        cJSON_AddNumberToObject(output, "avg_bitrate", feature_ratio(state->total_bytes * 8.0, duration_s));
        cJSON_AddNumberToObject(output, "avg_packet_rate", feature_ratio(state->total_packets, duration_s));
        cJSON_AddNumberToObject(output, "avg_throughput", throughput);
        cJSON_AddNumberToObject(output, "is_bulk_transfer",
            duration_s ? is_bulk_transfer(throughput) : MISSING_FEATURE);
        cJSON_AddNumberToObject(output, "short_connection_ratio",
            duration_s ? is_short_connection(duration_s) : MISSING_FEATURE);
    }

    // === enable_behavior_pattern: 流模式 (8 维) ===
    if (cfg->enable_behavior_pattern) {
        double asymmetry = calc_flow_asymmetry_ratio(state->fwd_bytes, state->bwd_bytes);
        // 仅在数值输出时替换无穷大，保留单向流原有的模式分类。
        cJSON_AddNumberToObject(output, "flow_asymmetry_ratio", finite_feature(asymmetry));
        cJSON_AddStringToObject(output, "flow_pattern", get_flow_pattern(asymmetry));

        double iat_cv = running_stats_cv(&state->iat_stats);
        cJSON_AddNumberToObject(output, "has_regular_intervals",
            has_regular_intervals(iat_cv) ? 1 : 0);

        cJSON_AddNumberToObject(output, "protocol_tcp_ratio",
            feature_ratio(state->tcp_packets, state->total_packets));
        cJSON_AddNumberToObject(output, "protocol_udp_ratio",
            feature_ratio(state->udp_packets, state->total_packets));
        cJSON_AddNumberToObject(output, "protocol_icmp_ratio",
            feature_ratio(state->icmp_packets, state->total_packets));
        cJSON_AddNumberToObject(output, "protocol_other_ratio",
            feature_ratio(state->total_packets - state->tcp_packets - state->udp_packets - state->icmp_packets,
                          state->total_packets));

        // 稀疏窗口只存非空窗口。
        double peak = MISSING_FEATURE;
        for (unsigned int i = 0; i < state->num_windows; ++i)
            peak = std::max(peak, state->window_bitrate[i]);
        cJSON_AddNumberToObject(output, "peak_bitrate", peak);
    }

    if (cfg->enable_behavior_bitrate) {
        const unsigned int n = state->num_windows;
        FeatureScratch scratch(n);
        double* sorted = scratch.sorted(state->window_bitrate, n);
        double sum = 0, sum_sq = 0;
        for (unsigned int i = 0; i < n; ++i) {
            const double value = state->window_bitrate[i];
            sum += value;
            sum_sq += value * value;
        }
        const double mean = feature_ratio(sum, n);
        const double stddev = n > 1 ?
            sqrt(std::max(0.0, (sum_sq - n * mean * mean) / (n - 1))) : 0;
        cJSON_AddNumberToObject(output, "instant_bitrate_mean", mean);
        cJSON_AddNumberToObject(output, "instant_bitrate_std", n ? stddev : MISSING_FEATURE);
        cJSON_AddNumberToObject(output, "instant_bitrate_min", n ? sorted[0] : MISSING_FEATURE);
        cJSON_AddNumberToObject(output, "instant_bitrate_max", n ? sorted[n - 1] : MISSING_FEATURE);
        add_quantiles(output, "instant_bitrate", sorted, n);
        cJSON_AddNumberToObject(output, "instant_bitrate_skew",
            n ? calc_skewness(state->window_bitrate, n, mean, stddev) : MISSING_FEATURE);
        cJSON_AddNumberToObject(output, "instant_bitrate_kurt",
            n ? calc_kurtosis(state->window_bitrate, n, mean, stddev) : MISSING_FEATURE);
        for (int p : {25, 50, 75, 90}) {
            char key[32];
            snprintf(key, sizeof(key), "bitrate_percentile_%d", p);
            cJSON_AddNumberToObject(output, key, n ? calc_percentile_double(sorted, n, p) : MISSING_FEATURE);
        }

        // 流量熵时间序列
        {
            double total_bytes_windows = 0;
            unsigned int valid_windows = 0;
            for (unsigned int i = 0; i < state->num_windows; i++) {
                if (state->window_byte_counts[i] > 0) {
                    total_bytes_windows += state->window_byte_counts[i];
                    valid_windows++;
                }
            }

            if (valid_windows > 0 && total_bytes_windows > 0) {
                double ent_sum = 0;
                double ent_peak = 0;
                for (unsigned int i = 0; i < state->num_windows; i++) {
                    if (state->window_byte_counts[i] > 0) {
                        double p = state->window_byte_counts[i] / total_bytes_windows;
                        double e = -p * log2(p);
                        ent_sum += e;
                        if (e > ent_peak) ent_peak = e;
                    }
                }
                cJSON_AddNumberToObject(output, "traffic_entropy_ts_mean", ent_sum / valid_windows);
                cJSON_AddNumberToObject(output, "traffic_entropy_ts_peak", ent_peak);
            } else {
                cJSON_AddNumberToObject(output, "traffic_entropy_ts_mean", 0);
                cJSON_AddNumberToObject(output, "traffic_entropy_ts_peak", 0);
            }
        }
    }
}
