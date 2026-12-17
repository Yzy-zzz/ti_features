#include "calc_iat.h"
#include "feature_config.h"
#include "calc_behavior.h"
#include "utils/scratch_buffer.h"

// double 版本的 IAT 熵（避免 ULL/double 类型别名问题）
static double calc_iat_entropy_double(double* seq, unsigned int n)
{
    if (!seq || n == 0) return 0;

    const int bin_count = 32;
    unsigned int bins[bin_count];
    memset(bins, 0, sizeof(bins));

    double min_v = seq[0], max_v = seq[0];
    for (unsigned int i = 1; i < n; i++) {
        if (seq[i] < min_v) min_v = seq[i];
        if (seq[i] > max_v) max_v = seq[i];
    }

    if (min_v == max_v) return 0;

    double span = max_v - min_v;
    for (unsigned int i = 0; i < n; i++) {
        int idx = (int)(((seq[i] - min_v) / span) * (bin_count - 1));
        if (idx < 0) idx = 0;
        if (idx >= bin_count) idx = bin_count - 1;
        bins[idx]++;
    }

    return calc_shannon_entropy(bins, bin_count);
}

// double 版本的 IAT 自相关
static double calc_iat_autocorr_double(double* seq, unsigned int n, int lag)
{
    if (!seq || n <= (unsigned int)lag || lag <= 0) return 0;

    double mean = 0;
    for (unsigned int i = 0; i < n; i++) {
        mean += seq[i];
    }
    mean /= n;

    double num = 0, den = 0;
    for (unsigned int i = 0; i < n - (unsigned int)lag; i++) {
        double d1 = seq[i] - mean;
        double d2 = seq[i + lag] - mean;
        num += d1 * d2;
        den += d1 * d1;
    }
    return (den > 0) ? (num / den) : 0;
}

// 更新 IAT 统计
void calc_iat_update(flow_feature_state_t* state,
                     unsigned long long ts_us,
                     int direction)
{
    if (state->total_packets == 1) {
        // 首包也是该方向的第一个时间戳，时间戳 0 同样有效。
        if (direction == DIR_FWD) state->last_fwd_us = ts_us;
        if (direction == DIR_BWD) state->last_bwd_us = ts_us;
        state->last_arrival_us = ts_us;
        return;
    }

    ti_feature_config_t* cfg = feat_config_get();
    unsigned long long iat = ts_us >= state->last_arrival_us ? ts_us - state->last_arrival_us : 0;

    // 全局 IAT 统计（被 iat_stats 使用）
    if (cfg->enable_iat_stats || (cfg->enable_behavior && cfg->enable_behavior_pattern)) {
        running_stats_update(&state->iat_stats, (double)iat);
    }

    // 前/后向 IAT 统计 + 数组记录（被 iat_fwd_bwd 使用）
    if (cfg->need_fwd_bwd_iats) {
        if (direction == DIR_FWD) {
            if (state->fwd_packets > 1) {
                unsigned long long fwd_iat = ts_us >= state->last_fwd_us ? ts_us - state->last_fwd_us : 0;
                running_stats_update(&state->fwd_iat.fwd, (double)fwd_iat);
                if (!state->sequence_truncated) {
                    state->fwd_iats[state->fwd_iat_count++] = fwd_iat;
                }
            }
        } else if (direction == DIR_BWD) {
            if (state->bwd_packets > 1) {
                unsigned long long bwd_iat = ts_us >= state->last_bwd_us ? ts_us - state->last_bwd_us : 0;
                running_stats_update(&state->bwd_iat.bwd, (double)bwd_iat);
                if (!state->sequence_truncated) {
                    state->bwd_iats[state->bwd_iat_count++] = bwd_iat;
                }
            }
        }
    }

    // IAT 序列 circular buffer（被 iat_stats + sequence 模块使用）
    if (cfg->need_iat_seq) {
        flow_sequence_push(state, &state->iat_seq, &iat);
    }

    // 活跃/空闲时间（被 iat_active 使用）
    if (cfg->enable_iat_active) {
        calc_active_idle_time(state, iat);
    }

    // 始终更新时间戳（burst_iat 在调用前已读取 last_arrival_us，必须保持更新）
    if (direction == DIR_FWD) {
        state->last_fwd_us = ts_us;
    } else if (direction == DIR_BWD) {
        state->last_bwd_us = ts_us;
    }
    state->last_arrival_us = ts_us;
}

// 更新活跃/空闲时间
void calc_active_idle_time(flow_feature_state_t* state,
                            unsigned long long iat_us)
{
    ti_feature_config_t* cfg = feat_config_get();

    if (iat_us <= cfg->active_iat_threshold_us) {
        state->active_time_us += iat_us;
    } else {
        state->idle_time_us += iat_us;
    }
}

// 更新响应延迟（请求 - 响应配对）
void calc_response_delay(flow_feature_state_t* state,
                         unsigned long long ts_us,
                         int direction)
{
    if (direction == DIR_FWD) {
        // 记录请求时间
        state->last_req_ts = ts_us;
        state->has_request = 1;
    } else if (direction == DIR_BWD && state->has_request) {
        // 计算响应延迟
        unsigned long long delay_us = ts_us >= state->last_req_ts ? ts_us - state->last_req_ts : 0;

        if (!state->sequence_truncated) {
            state->resp_delays[state->resp_delay_count++] = (double)delay_us / 1000.0;  // 转为 ms
        }
        state->has_request = 0;
    }
}

// 计算 IAT 派生特征 - 优化版本：使用临时 buffer 复用
void calc_derived_iat(flow_feature_state_t* state, cJSON* output)
{
    ti_feature_config_t* cfg = feat_config_get();

    // === enable_iat_stats: IAT 基本统计 + 熵/自相关 + 序列统计 + log IAT (35 维) ===
    if (cfg->enable_iat_stats) {
        // 从 circular buffer 直接读取，避免 malloc
        unsigned int iat_count = circular_buffer_count(&state->iat_seq);

        // IAT 基本统计
        cJSON_AddNumberToObject(output, "iat_mean", state->iat_stats.mean);
        cJSON_AddNumberToObject(output, "iat_std", running_stats_std(&state->iat_stats));
        cJSON_AddNumberToObject(output, "iat_min", state->iat_stats.count ? state->iat_stats.min_val : 0);
        cJSON_AddNumberToObject(output, "iat_max", state->iat_stats.count ? state->iat_stats.max_val : 0);
        cJSON_AddNumberToObject(output, "iat_skew", running_stats_skew(&state->iat_stats));
        cJSON_AddNumberToObject(output, "iat_kurt", running_stats_kurt(&state->iat_stats));

        // IAT 变异系数
        double iat_cv = running_stats_cv(&state->iat_stats);
        cJSON_AddNumberToObject(output, "interval_coefficient_of_variation", iat_cv);

        if (iat_count) {
            FeatureScratch scratch(iat_count);
            double* temp_buf = scratch.data();
            for (unsigned int i = 0; i < iat_count; i++) {
                temp_buf[i] = *(unsigned long long*)circular_buffer_get(&state->iat_seq, i);
            }

            cJSON_AddNumberToObject(output, "iat_entropy", calc_iat_entropy_double(temp_buf, iat_count));
            cJSON_AddNumberToObject(output, "iat_autocorr_lag_1", calc_iat_autocorr_double(temp_buf, iat_count, 1));
            cJSON_AddNumberToObject(output, "iat_autocorr_lag_2", calc_iat_autocorr_double(temp_buf, iat_count, 2));
            cJSON_AddNumberToObject(output, "iat_autocorr_lag_3", calc_iat_autocorr_double(temp_buf, iat_count, 3));
            cJSON_AddNumberToObject(output, "iat_autocorr_lag_4", calc_iat_autocorr_double(temp_buf, iat_count, 4));
            cJSON_AddNumberToObject(output, "iat_autocorr_lag_5", calc_iat_autocorr_double(temp_buf, iat_count, 5));

            // 间隔比率
            if (iat_count > 1) {
                double ratio_sum = 0;
                unsigned int ratio_n = 0;
                for (unsigned int i = 1; i < iat_count; i++) {
                    if (temp_buf[i - 1] > 0) {
                        ratio_sum += temp_buf[i] / temp_buf[i - 1];
                        ratio_n++;
                    }
                }
                cJSON_AddNumberToObject(output, "interval_ratio_mean", (ratio_n > 0) ? (ratio_sum / ratio_n) : 0);
            } else {
                cJSON_AddNumberToObject(output, "interval_ratio_mean", 0);
            }

            // 顺序相关特征算完后再排序。log1p 单调递增，不需要第二次排序。
            std::sort(temp_buf, temp_buf + iat_count);
            add_quantiles(output, "iat", temp_buf, iat_count);
            add_sorted_statistics(output, "iat_sequence", temp_buf, iat_count);
            for (unsigned int i = 0; i < iat_count; ++i)
                temp_buf[i] = log1p(temp_buf[i]);
            add_sorted_statistics(output, "log_iat_sequence", temp_buf, iat_count);
        } else {
            // 只有确实没有样本时才填零。
            cJSON_AddNumberToObject(output, "iat_entropy", 0);
            cJSON_AddNumberToObject(output, "iat_autocorr_lag_1", 0);
            cJSON_AddNumberToObject(output, "iat_autocorr_lag_2", 0);
            cJSON_AddNumberToObject(output, "iat_autocorr_lag_3", 0);
            cJSON_AddNumberToObject(output, "iat_autocorr_lag_4", 0);
            cJSON_AddNumberToObject(output, "iat_autocorr_lag_5", 0);
            cJSON_AddNumberToObject(output, "iat_median", 0);
            cJSON_AddNumberToObject(output, "iat_q1", 0);
            cJSON_AddNumberToObject(output, "iat_q3", 0);
            cJSON_AddNumberToObject(output, "interval_ratio_mean", 0);
            cJSON_AddNumberToObject(output, "iat_sequence_mean", 0);
            cJSON_AddNumberToObject(output, "iat_sequence_std", 0);
            cJSON_AddNumberToObject(output, "iat_sequence_min", 0);
            cJSON_AddNumberToObject(output, "iat_sequence_max", 0);
            cJSON_AddNumberToObject(output, "iat_sequence_median", 0);
            cJSON_AddNumberToObject(output, "iat_sequence_q1", 0);
            cJSON_AddNumberToObject(output, "iat_sequence_q3", 0);
            cJSON_AddNumberToObject(output, "iat_sequence_skew", 0);
            cJSON_AddNumberToObject(output, "iat_sequence_kurt", 0);
            cJSON_AddNumberToObject(output, "log_iat_sequence_mean", 0);
            cJSON_AddNumberToObject(output, "log_iat_sequence_std", 0);
            cJSON_AddNumberToObject(output, "log_iat_sequence_min", 0);
            cJSON_AddNumberToObject(output, "log_iat_sequence_max", 0);
            cJSON_AddNumberToObject(output, "log_iat_sequence_median", 0);
            cJSON_AddNumberToObject(output, "log_iat_sequence_q1", 0);
            cJSON_AddNumberToObject(output, "log_iat_sequence_q3", 0);
            cJSON_AddNumberToObject(output, "log_iat_sequence_skew", 0);
            cJSON_AddNumberToObject(output, "log_iat_sequence_kurt", 0);
        }
    }

    // === enable_iat_fwd_bwd: 前向/后向 IAT 统计 (20 维) ===
    if (cfg->enable_iat_fwd_bwd) {
        // === 前向 IAT 详细统计 - 使用临时 buffer ===
        cJSON_AddNumberToObject(output, "fwd_iat_mean", state->fwd_iat.fwd.mean);
        cJSON_AddNumberToObject(output, "fwd_iat_std", running_stats_std(&state->fwd_iat.fwd));
        cJSON_AddNumberToObject(output, "fwd_iat_cv", running_stats_cv(&state->fwd_iat.fwd));
        cJSON_AddNumberToObject(output, "fwd_iat_min", state->fwd_iat.fwd.count ? state->fwd_iat.fwd.min_val : 0);
        cJSON_AddNumberToObject(output, "fwd_iat_max", state->fwd_iat.fwd.count ? state->fwd_iat.fwd.max_val : 0);
        cJSON_AddNumberToObject(output, "fwd_iat_skew", running_stats_skew(&state->fwd_iat.fwd));
        cJSON_AddNumberToObject(output, "fwd_iat_kurt", running_stats_kurt(&state->fwd_iat.fwd));

        if (state->fwd_iat_count) {
            FeatureScratch scratch(state->fwd_iat_count);
            add_quantiles(output, "fwd_iat", scratch.sorted(state->fwd_iats, state->fwd_iat_count),
                          state->fwd_iat_count);
        }
        // === 后向 IAT 详细统计 - 使用临时 buffer ===
        cJSON_AddNumberToObject(output, "bwd_iat_mean", state->bwd_iat.bwd.mean);
        cJSON_AddNumberToObject(output, "bwd_iat_std", running_stats_std(&state->bwd_iat.bwd));
        cJSON_AddNumberToObject(output, "bwd_iat_cv", running_stats_cv(&state->bwd_iat.bwd));
        cJSON_AddNumberToObject(output, "bwd_iat_min", state->bwd_iat.bwd.count ? state->bwd_iat.bwd.min_val : 0);
        cJSON_AddNumberToObject(output, "bwd_iat_max", state->bwd_iat.bwd.count ? state->bwd_iat.bwd.max_val : 0);
        cJSON_AddNumberToObject(output, "bwd_iat_skew", running_stats_skew(&state->bwd_iat.bwd));
        cJSON_AddNumberToObject(output, "bwd_iat_kurt", running_stats_kurt(&state->bwd_iat.bwd));

        if (state->bwd_iat_count) {
            FeatureScratch scratch(state->bwd_iat_count);
            add_quantiles(output, "bwd_iat", scratch.sorted(state->bwd_iats, state->bwd_iat_count),
                          state->bwd_iat_count);
        }
    }

    // === enable_iat_active: 活跃/空闲时间 (3 维) ===
    if (cfg->enable_iat_active) {
        unsigned long long total_time = state->active_time_us + state->idle_time_us;
        cJSON_AddNumberToObject(output, "active_time", (double)state->active_time_us / 1000000.0);
        cJSON_AddNumberToObject(output, "idle_time", (double)state->idle_time_us / 1000000.0);
        if (total_time > 0) {
            cJSON_AddNumberToObject(output, "active_time_ratio",
                (double)state->active_time_us / total_time);
        }
    }

    if (cfg->enable_iat_response && state->resp_delay_count) {
        FeatureScratch scratch(state->resp_delay_count);
        double* sorted = scratch.sorted(state->resp_delays, state->resp_delay_count);
        running_stats_t stats;
        running_stats_init(&stats);
        for (unsigned int i = 0; i < state->resp_delay_count; ++i)
            running_stats_update(&stats, sorted[i]);
        add_moments(output, "response_delay", stats);
        add_quantiles(output, "response_delay", sorted, state->resp_delay_count);
        cJSON_AddNumberToObject(output, "is_interactive_session", is_interactive_session(stats.mean) ? 1 : 0);
    }
}
