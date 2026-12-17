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
        std::copy(src, src + count, data_);
        std::sort(data_, data_ + count);
        return data_;
    }
private:
    std::vector<double> large_;
    double* data_;
};

// 调用者可传入全流的在线统计；分位数始终只读取当前已采集的样本。
static inline void add_quantiles(cJSON* output, const char* prefix, double* sorted, int n)
{
    char key[96];
    snprintf(key, sizeof(key), "%s_median", prefix);
    cJSON_AddNumberToObject(output, key, calc_median_double(sorted, n));
    snprintf(key, sizeof(key), "%s_q1", prefix);
    cJSON_AddNumberToObject(output, key, calc_q1_double(sorted, n));
    snprintf(key, sizeof(key), "%s_q3", prefix);
    cJSON_AddNumberToObject(output, key, calc_q3_double(sorted, n));
}

static inline void add_moments(cJSON* output, const char* prefix, running_stats_t& stats)
{
    char key[96];
    const auto add = [&](const char* suffix, double value) {
        snprintf(key, sizeof(key), "%s_%s", prefix, suffix);
        cJSON_AddNumberToObject(output, key, value);
    };
    add("mean", stats.mean);
    add("std", running_stats_std(&stats));
    add("min", stats.min_val);
    add("max", stats.max_val);
    add("skew", running_stats_skew(&stats));
    add("kurt", running_stats_kurt(&stats));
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
