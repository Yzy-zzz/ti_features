#include "calc_basic.h"
#include "calc_payload.h"
#include "feature_config.h"
#include "utils/stats_utils.h"
#include "utils/scratch_buffer.h"
#include <ctype.h>

// 更新基础计数器
void calc_basic_counters(flow_feature_state_t* state,
                         int direction,
                         unsigned int pkt_len,
                         unsigned int payload_len)
{
    state->total_packets++;
    state->l2_packets++;
    state->total_bytes += pkt_len;

    ti_feature_config_t* cfg = feat_config_get();

    if (direction == DIR_FWD) {
        state->fwd_packets++;
        state->fwd_bytes += pkt_len;
        state->fwd_payload_bytes += payload_len;
        if (cfg->need_payload_dir && payload_len > 0) {
            running_stats_update(&state->fwd_payload_stats, (double)payload_len);
            if (!state->sequence_truncated) {
                state->fwd_payload_sizes[state->fwd_payload_count++] = payload_len;
            }
        }
    } else if (direction == DIR_BWD) {
        state->bwd_packets++;
        state->bwd_bytes += pkt_len;
        state->bwd_payload_bytes += payload_len;
        if (cfg->need_payload_dir && payload_len > 0) {
            running_stats_update(&state->bwd_payload_stats, (double)payload_len);
            if (!state->sequence_truncated) {
                state->bwd_payload_sizes[state->bwd_payload_count++] = payload_len;
            }
        }
    }
}

// 更新包长统计
void calc_packet_length_stats(flow_feature_state_t* state,
                               int direction,
                               unsigned int pkt_len)
{
    ti_feature_config_t* cfg = feat_config_get();

    // Welford 统计 + 小/大包计数（被 basic_pkt_length 使用）
    if (cfg->enable_basic && cfg->enable_basic_pkt_length) {
        running_stats_update(&state->pkt_len_stats, (double)pkt_len);
        if (pkt_len <= cfg->small_pkt_threshold) state->small_pkt_count++;
        if (pkt_len >= cfg->large_pkt_threshold) state->large_pkt_count++;
    }

    // 方向包长统计（被 basic_pkt_length + fft_fwd/bwd 使用）
    if (cfg->need_fwd_bwd_pkt_lens) {
        if (direction == DIR_FWD) running_stats_update(&state->fwd_pkt_len.fwd, pkt_len);
        if (direction == DIR_BWD) running_stats_update(&state->bwd_pkt_len.bwd, pkt_len);
    }

    // pkt_len_seq circular buffer（被 fft_global + sequence 模块使用）
    if (cfg->need_pkt_len_seq) {
        flow_sequence_push(state, &state->pkt_len_seq, &pkt_len);
    }

    // 记录前 N 包（被 basic_first_n 使用）
    if (cfg->need_first_n && state->first_n_lens && state->first_n_count < state->first_n_capacity) {
        state->first_n_lens[state->first_n_count++] = pkt_len;
    }

    // 记录方向包长数组（被 basic_pkt_length 分位数 + fft_fwd/bwd 使用）
    if (cfg->need_fwd_bwd_pkt_lens) {
        if (direction == DIR_FWD && !state->sequence_truncated) {
            state->fwd_pkt_lens[state->fwd_pkt_len_count++] = pkt_len;
        } else if (direction == DIR_BWD && !state->sequence_truncated) {
            state->bwd_pkt_lens[state->bwd_pkt_len_count++] = pkt_len;
        }
    }
}

// 更新 Payload 统计
void calc_payload_stats(flow_feature_state_t* state,
                        unsigned char* payload,
                        unsigned int payload_len)
{
    if (payload_len == 0) {
        return;
    }

    // 更新 payload 大小统计
    running_stats_update(&state->payload_size_stats, (double)payload_len);
    flow_sequence_push(state, &state->payload_size_seq, &payload_len);

    if (state->has_last_payload_len) {
        double diff = fabs((double)payload_len - state->last_payload_len);
        running_stats_update(&state->payload_size_diff_stats, diff);
        unsigned int diff_u = (unsigned int)diff;
        flow_sequence_push(state, &state->payload_size_diff_seq, &diff_u);
    }
    state->last_payload_len = payload_len;
    state->has_last_payload_len = 1;

    state->payload_total_bytes += payload_len;
    state->payload_non_empty_count++;

    if (!feat_config_get()->enable_payload_stats) return;

    // Payload 高级统计（按包采样）
    running_stats_update(&state->payload_entropy_stats, calc_byte_entropy(payload, payload_len));
    running_stats_update(&state->payload_markov_entropy_stats, calc_markov_entropy(payload, payload_len));
    running_stats_update(&state->payload_compression_ratio_stats, calc_compression_ratio(payload, payload_len));
    if (payload_len > 1) {
        double mean = 0;
        for (unsigned int i = 0; i < payload_len; i++) {
            mean += payload[i];
        }
        mean /= payload_len;
        double num = 0, den = 0;
        for (unsigned int i = 0; i + 1 < payload_len; i++) {
            double d1 = payload[i] - mean;
            double d2 = payload[i + 1] - mean;
            num += d1 * d2;
            den += d1 * d1;
        }
        running_stats_update(&state->payload_autocorr_lag1_stats, (den > 0) ? (num / den) : 0);
    }

    // 协议形态识别标志
    if (payload_looks_like_http(payload, payload_len)) state->payload_looks_like_http = 1;
    if (payload_looks_like_json(payload, payload_len)) state->payload_looks_like_json = 1;
    if (payload_looks_like_xml(payload, payload_len)) state->payload_looks_like_xml = 1;
    if (payload_looks_like_tls(payload, payload_len)) state->payload_looks_like_tls = 1;
    if (payload_looks_like_ssh(payload, payload_len)) state->payload_looks_like_ssh = 1;

    // 更新字节值直方图（16 个 bin，每 bin 16 个值）
    for (unsigned int i = 0; i < payload_len; i++) {
        int bin = payload[i] / 16;
        if (bin < 16) {
            state->payload_byte_hist[bin]++;
        }
        state->payload_byte_hist_full[payload[i]]++;
        running_stats_update(&state->payload_byte_stats, (double)payload[i]);

        // 统计可打印字符和字母数字
        if (payload[i] >= 32 && payload[i] <= 126) {
            state->payload_printable_count++;
        }
        if (isalnum(payload[i])) {
            state->payload_alnum_count++;
        }

        if (state->payload_first_bytes_count < sizeof(state->payload_first_bytes)) {
            state->payload_first_bytes[state->payload_first_bytes_count++] = payload[i];
        }
    }

    // 计算 mod 统计
    unsigned int mods[] = {2, 4, 8, 16, 32, 64, 128, 256};
    for (int i = 0; i < 8; i++) {
        running_stats_update(&state->payload_mod[i], (double)(payload_len % mods[i]));
    }
}

// 检测 Payload 魔数/协议特征
void calc_payload_magic(flow_feature_state_t* state,
                        unsigned char* payload,
                        unsigned int payload_len)
{
    if (payload_len < 4) {
        return;
    }

    // HTTP GET
    if (payload_len >= 4 && memcmp(payload, "GET ", 4) == 0) {
        state->payload_magic_HTTP_GET = 1;
    }

    // HTTP POST
    if (payload_len >= 5 && memcmp(payload, "POST ", 5) == 0) {
        state->payload_magic_HTTP_POST = 1;
    }

    // TLS 握手 (0x16 0x03 xx)
    if (payload_len >= 3 && payload[0] == 0x16 && payload[1] == 0x03) {
        if (payload[2] == 0x00 || payload[2] == 0x01) {
            state->payload_magic_TLS_1_0 = 1;
        } else if (payload[2] == 0x02) {
            state->payload_magic_TLS_1_1 = 1;
        } else if (payload[2] == 0x03) {
            state->payload_magic_TLS_1_2 = 1;
        } else if (payload[2] == 0x04) {
            state->payload_magic_TLS_1_3 = 1;
        }
    }

    // SSH (以 "SSH-" 开头)
    if (payload_len >= 4 && memcmp(payload, "SSH-", 4) == 0) {
        state->payload_magic_SSH = 1;
    }

    // JPEG (0xFFD8)
    if (payload_len >= 2 && payload[0] == 0xFF && payload[1] == 0xD8) {
        state->payload_magic_JPEG = 1;
    }

    // PNG (0x89PNG)
    if (payload_len >= 4 && payload[0] == 0x89 &&
        memcmp(payload + 1, "PNG", 3) == 0) {
        state->payload_magic_PNG = 1;
    }

    // GIF (GIF87a or GIF89a)
    if (payload_len >= 6 && memcmp(payload, "GIF8", 4) == 0 &&
        (payload[4] == '7' || payload[4] == '9') && payload[5] == 'a') {
        state->payload_magic_GIF = 1;
    }
}

// 计算派生特征 - 优化版本：使用临时 buffer 复用，避免 malloc
void calc_derived_basic(flow_feature_state_t* state, cJSON* output)
{
    ti_feature_config_t* cfg = feat_config_get();

    // === enable_basic_ratios: 基础比率 (5 维) ===
    if (cfg->enable_basic_ratios) {
        // 前后向包数比
        double fwd_bwd_pkt_ratio = (state->bwd_packets > 0) ?
            (double)state->fwd_packets / state->bwd_packets : INFINITY;
        cJSON_AddNumberToObject(output, "fwd_bwd_packet_ratio", fwd_bwd_pkt_ratio);

        // 前后向字节比
        double fwd_bwd_byte_ratio = (state->bwd_bytes > 0) ?
            (double)state->fwd_bytes / state->bwd_bytes : INFINITY;
        cJSON_AddNumberToObject(output, "fwd_bwd_byte_ratio", fwd_bwd_byte_ratio);

        // 平均包长
        double avg_pkt_len = (state->total_packets > 0) ?
            (double)state->total_bytes / state->total_packets : 0;
        cJSON_AddNumberToObject(output, "avg_packet_length", avg_pkt_len);

        // 前向平均包长
        double fwd_avg_pkt_len = (state->fwd_packets > 0) ?
            (double)state->fwd_bytes / state->fwd_packets : 0;
        cJSON_AddNumberToObject(output, "fwd_avg_packet_length", fwd_avg_pkt_len);

        // 后向平均包长
        double bwd_avg_pkt_len = (state->bwd_packets > 0) ?
            (double)state->bwd_bytes / state->bwd_packets : 0;
        cJSON_AddNumberToObject(output, "bwd_avg_packet_length", bwd_avg_pkt_len);
    }

    // === enable_basic_payload_dir: 前/后向 Payload 统计 (20 维) ===
    if (cfg->enable_basic_payload_dir) {
        // 前向 payload 统计
        cJSON_AddNumberToObject(output, "fwd_total_payload", state->fwd_payload_bytes);
        if (state->fwd_packets > 0) {
            cJSON_AddNumberToObject(output, "fwd_payload_mean",
                (double)state->fwd_payload_bytes / state->fwd_packets);
        }

        cJSON_AddNumberToObject(output, "fwd_payload_std", running_stats_std(&state->fwd_payload_stats));
        cJSON_AddNumberToObject(output, "fwd_payload_min",
            (state->fwd_payload_stats.count > 0) ? state->fwd_payload_stats.min_val : 0);
        cJSON_AddNumberToObject(output, "fwd_payload_max",
            (state->fwd_payload_stats.count > 0) ? state->fwd_payload_stats.max_val : 0);

        // 后向 payload 统计
        cJSON_AddNumberToObject(output, "bwd_total_payload", state->bwd_payload_bytes);
        if (state->bwd_packets > 0) {
            cJSON_AddNumberToObject(output, "bwd_payload_mean",
                (double)state->bwd_payload_bytes / state->bwd_packets);
        }

        cJSON_AddNumberToObject(output, "bwd_payload_std", running_stats_std(&state->bwd_payload_stats));
        cJSON_AddNumberToObject(output, "bwd_payload_min",
            (state->bwd_payload_stats.count > 0) ? state->bwd_payload_stats.min_val : 0);
        cJSON_AddNumberToObject(output, "bwd_payload_max",
            (state->bwd_payload_stats.count > 0) ? state->bwd_payload_stats.max_val : 0);

        // 在线矩覆盖所有非空载荷，排序只使用采集到的前缀。
        if (state->fwd_payload_stats.count) {
            cJSON_AddNumberToObject(output, "fwd_payload_skew", running_stats_skew(&state->fwd_payload_stats));
            cJSON_AddNumberToObject(output, "fwd_payload_kurt", running_stats_kurt(&state->fwd_payload_stats));
        }
        if (state->bwd_payload_stats.count) {
            cJSON_AddNumberToObject(output, "bwd_payload_skew", running_stats_skew(&state->bwd_payload_stats));
            cJSON_AddNumberToObject(output, "bwd_payload_kurt", running_stats_kurt(&state->bwd_payload_stats));
        }
        FeatureScratch scratch(MAX(state->fwd_payload_count, state->bwd_payload_count));
        if (state->fwd_payload_count)
            add_quantiles(output, "fwd_payload", scratch.sorted(state->fwd_payload_sizes,
                state->fwd_payload_count), state->fwd_payload_count);
        if (state->bwd_payload_count)
            add_quantiles(output, "bwd_payload", scratch.sorted(state->bwd_payload_sizes,
                state->bwd_payload_count), state->bwd_payload_count);
    }

    if (cfg->enable_basic_first_n && state->first_n_count) {
        FeatureScratch scratch(state->first_n_count);
        add_sorted_statistics(output, "first_n_packets_length",
            scratch.sorted(state->first_n_lens, state->first_n_count), state->first_n_count);
    }

    // === enable_basic_pkt_length: 包长统计 (22 维) ===
    if (cfg->enable_basic_pkt_length) {
        // 小包/大包比例（使用 DATA 阶段增量维护的计数器）
        unsigned long pkt_count = state->total_packets;
        if (pkt_count > 0) {
            cJSON_AddNumberToObject(output, "small_packet_ratio",
                (double)state->small_pkt_count / pkt_count);
            cJSON_AddNumberToObject(output, "large_packet_ratio",
                (double)state->large_pkt_count / pkt_count);
        } else {
            cJSON_AddNumberToObject(output, "small_packet_ratio", 0);
            cJSON_AddNumberToObject(output, "large_packet_ratio", 0);
        }

        FeatureScratch scratch(MAX(state->fwd_pkt_len_count, state->bwd_pkt_len_count));
        running_stats_t& fwd = state->fwd_pkt_len.fwd;
        running_stats_t& bwd = state->bwd_pkt_len.bwd;
        if (fwd.count) {
            add_moments(output, "fwd_packet_length", fwd);
            cJSON_AddNumberToObject(output, "fwd_packet_length_cv", running_stats_cv(&fwd));
        }
        if (bwd.count) {
            add_moments(output, "bwd_packet_length", bwd);
            cJSON_AddNumberToObject(output, "bwd_packet_length_cv", running_stats_cv(&bwd));
        }
        if (state->fwd_pkt_len_count)
            add_quantiles(output, "fwd_packet_length", scratch.sorted(state->fwd_pkt_lens,
                state->fwd_pkt_len_count), state->fwd_pkt_len_count);
        if (state->bwd_pkt_len_count)
            add_quantiles(output, "bwd_packet_length", scratch.sorted(state->bwd_pkt_lens,
                state->bwd_pkt_len_count), state->bwd_pkt_len_count);
    }
}
