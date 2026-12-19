#ifndef TI_SCRATCH_BUFFER_H_
#define TI_SCRATCH_BUFFER_H_

#include <algorithm>
#include <vector>
#include "stats_utils.h"
#include "../feature_stats.h"

// 仅在输出阶段使用。每线程复用一块工作区，超大流用完即释放，不在流状态中保存指针。
// 同一作用域内的排序/统计依次执行，下一次调用会覆盖上一次的内容。
class FeatureScratch {
public:
    explicit FeatureScratch(size_t count)
    {
        static thread_local std::vector<double> cache;
        std::vector<double>& buffer = count <= 65536 ? cache : large_;
        buffer.resize(count);
        data_ = buffer.data();
    }
    double* data() const { return data_; }

    template<typename T>
    double* sorted(const T* src, size_t count)
    {
        if (!count) return nullptr;
        std::copy(src, src + count, data_);
        std::sort(data_, data_ + count);
        return data_;
    }
private:
    std::vector<double> large_;
    double* data_;
};

static inline void add_quantile_values(cJSON* output, const char* prefix,
                                       double median, double q1, double q3)
{
    char key[96];
    snprintf(key, sizeof(key), "%s_median", prefix);
    cJSON_AddNumberToObject(output, key, median);
    snprintf(key, sizeof(key), "%s_q1", prefix);
    cJSON_AddNumberToObject(output, key, q1);
    snprintf(key, sizeof(key), "%s_q3", prefix);
    cJSON_AddNumberToObject(output, key, q3);
}

static inline void add_quantiles(cJSON* output, const char* prefix, double* sorted, int n)
{
    add_quantile_values(output, prefix,
        n ? calc_median_double(sorted, n) : MISSING_FEATURE,
        n ? calc_q1_double(sorted, n) : MISSING_FEATURE,
        n ? calc_q3_double(sorted, n) : MISSING_FEATURE);
}

static inline void add_moments(cJSON* output, const char* prefix, running_stats_t& stats)
{
    char key[96];
    const auto add = [&](const char* suffix, double value) {
        snprintf(key, sizeof(key), "%s_%s", prefix, suffix);
        cJSON_AddNumberToObject(output, key, stats.count ? finite_feature(value) : MISSING_FEATURE);
    };
    add("mean", stats.mean);
    add("std", running_stats_std(&stats));
    add("min", stats.min_val);
    add("max", stats.max_val);
    add("skew", running_stats_skew(&stats));
    add("kurt", running_stats_kurt(&stats));
}

// 在线统计覆盖全流。分位数单独判断已采集的前缀，保留原有整数取整规则。
// 流的序列只追加、不回绕，只排序副本。
static inline void add_uint_statistics(cJSON* output, const char* prefix,
                                       running_stats_t& stats, const circular_buffer_t& seq)
{
    add_moments(output, prefix, stats);
    const int n = static_cast<int>(seq.count);
    unsigned int* sorted = copy_and_sort_uint(static_cast<unsigned int*>(seq.data), n);
    add_quantile_values(output, prefix,
        sorted ? calc_median_uint(sorted, n) : MISSING_FEATURE,
        sorted ? calc_q1_uint(sorted, n) : MISSING_FEATURE,
        sorted ? calc_q3_uint(sorted, n) : MISSING_FEATURE);
    free(sorted);
}

static inline void add_sorted_statistics(cJSON* output, const char* prefix, double* sorted, int n)
{
    running_stats_t stats;
    running_stats_init(&stats);
    for (int i = 0; i < n; ++i) running_stats_update(&stats, sorted[i]);
    add_moments(output, prefix, stats);
    add_quantiles(output, prefix, sorted, n);
}

#endif
