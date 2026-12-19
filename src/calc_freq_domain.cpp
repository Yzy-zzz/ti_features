#include "calc_freq_domain.h"
#include "feature_config.h"
#include "utils/fft.h"
#include "utils/stats_utils.h"
#include <stdexcept>

// 计算全量包长序列 FFT
int calc_fft_all(flow_feature_state_t* state, fft_result_t* result)
{
    if (state->pkt_len_seq.count < 2) return -1;
    return fft_compute(static_cast<unsigned int*>(state->pkt_len_seq.data),
                       state->pkt_len_seq.count, result);
}

// 计算前向包 FFT
int calc_fft_fwd(flow_feature_state_t* state, fft_result_t* result)
{
    if (state->fwd_pkt_len_count < 2) {
        return -1;
    }
    return fft_compute(state->fwd_pkt_lens, state->fwd_pkt_len_count, result);
}

// 计算后向包 FFT
int calc_fft_bwd(flow_feature_state_t* state, fft_result_t* result)
{
    if (state->bwd_pkt_len_count < 2) {
        return -1;
    }
    return fft_compute(state->bwd_pkt_lens, state->bwd_pkt_len_count, result);
}

// 三个方向共用一套输出。样本不足时跳过 FFT，保留该组的全部键。
static void output_fft_group(flow_feature_state_t* state, cJSON* output, const char* prefix,
                             unsigned int count, int (*compute)(flow_feature_state_t*, fft_result_t*),
                             bool global = false)
{
    fft_result_t result = {};
    const bool valid = count >= 2;
    if (valid && compute(state, &result) != 0)
        throw std::runtime_error("FFT failed");

    const bool has_peaks = valid && fft_get_top_k(&result, FFT_MAX_TOP_K) == 0;
    char key[64];
    for (int i = 0; i < FFT_MAX_TOP_K; ++i) {
        snprintf(key, sizeof(key), "%s_fft_freq_%d_idx", prefix, i);
        cJSON_AddNumberToObject(output, key, has_peaks ? result.top_k_indices[i] : MISSING_FEATURE);
        snprintf(key, sizeof(key), "%s_fft_mag_%d", prefix, i);
        cJSON_AddNumberToObject(output, key, has_peaks ? result.top_k_mags[i] : MISSING_FEATURE);
    }

    const auto magnitude = [&](const char* suffix, double value) {
        snprintf(key, sizeof(key), "%s_fft_magnitude_%s", prefix, suffix);
        cJSON_AddNumberToObject(output, key, valid ? finite_feature(value) : MISSING_FEATURE);
    };
    magnitude("mean", result.mag_mean);
    magnitude("std", result.mag_std);
    magnitude("min", result.mag_min);
    magnitude("max", result.mag_max);
    magnitude("median", result.mag_median);
    magnitude("q1", result.mag_q1);
    magnitude("q3", result.mag_q3);
    magnitude("skew", result.mag_skew);
    magnitude("kurt", result.mag_kurt);
    if (global)
        cJSON_AddNumberToObject(output, "psd_peak",
            has_peaks ? fft_compute_psd_peak(&result) : MISSING_FEATURE);
    fft_result_destroy(&result);
}

void calc_derived_fft(flow_feature_state_t* state, cJSON* output)
{
    const ti_feature_config_t* cfg = feat_config_get();
    if (cfg->enable_fft_global)
        output_fft_group(state, output, "all", state->pkt_len_seq.count, calc_fft_all, true);
    if (cfg->enable_fft_fwd)
        output_fft_group(state, output, "fwd", state->fwd_pkt_len_count, calc_fft_fwd);
    if (cfg->enable_fft_bwd)
        output_fft_group(state, output, "bwd", state->bwd_pkt_len_count, calc_fft_bwd);
}

// 计算功率谱密度峰值
double calc_psd_peak(fft_result_t* result)
{
    return fft_compute_psd_peak(result);
}
