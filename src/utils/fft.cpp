#include "utils/fft.h"
#include <limits.h>
#include <utility>

static int compare_double(const void* a, const void* b)
{
    const double da = *(const double*)a;
    const double db = *(const double*)b;
    if (da < db) return -1;
    if (da > db) return 1;
    return 0;
}

// 蝴蝶运算
static int fft_butterfly(double* real, double* imag, int n)
{
    if (!real || !imag || n <= 0) {
        return -1;
    }

    // 输入已补零到 2 的幂，原地做基 2 FFT。全量长流不能再逐频点遍历所有包。
    for (int i = 1, j = 0; i < n; ++i) {
        int bit = n >> 1;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            std::swap(real[i], real[j]);
            std::swap(imag[i], imag[j]);
        }
    }
    const double pi = 3.14159265358979323846;
    for (int half = 1; half < n; half *= 2) {
        for (int k = 0; k < half; ++k) {
            const double angle = -pi * k / half;
            const double wr = cos(angle), wi = sin(angle);
            for (int i = k; i < n; i += 2 * half) {
                const int j = i + half;
                const double re = wr * real[j] - wi * imag[j];
                const double im = wr * imag[j] + wi * real[j];
                real[j] = real[i] - re;
                imag[j] = imag[i] - im;
                real[i] += re;
                imag[i] += im;
            }
        }
    }
    return 0;
}

// 计算 FFT
int fft_compute(unsigned int* input, int n, fft_result_t* result)
{
    if (!input || n <= 0 || !result) {
        return -1;
    }

    memset(result, 0, sizeof(*result));

    // 确保 n 是 2 的幂
    int fft_size = 1;
    while (fft_size < n) {
        if (fft_size > INT_MAX / 2) {
            return -1;
        }
        fft_size *= 2;
    }

    // 分配并初始化输入
    double* real = (double*)calloc(fft_size, sizeof(double));
    double* imag = (double*)calloc(fft_size, sizeof(double));

    if (!real || !imag) {
        free(real);
        free(imag);
        return -1;
    }

    for (int i = 0; i < n; i++) {
        real[i] = (double)input[i];
    }

    if (fft_butterfly(real, imag, fft_size) != 0) {
        free(real);
        free(imag);
        return -1;
    }

    // 计算幅值
    result->n = fft_size / 2;  // 只取前半部分（奈奎斯特频率）
    if (result->n <= 0) {
        free(real);
        free(imag);
        return -1;
    }

    result->magnitudes = (double*)malloc(result->n * sizeof(double));
    result->frequencies = (double*)malloc(result->n * sizeof(double));

    if (!result->magnitudes || !result->frequencies) {
        fft_result_destroy(result);
        free(real);
        free(imag);
        return -1;
    }

    for (int i = 0; i < result->n; i++) {
        result->magnitudes[i] = sqrt(real[i] * real[i] + imag[i] * imag[i]);
        result->frequencies[i] = (double)i / fft_size;  // 归一化频率
    }

    // 计算统计
    if (fft_compute_statistics(result) != 0) {
        fft_result_destroy(result);
        free(real);
        free(imag);
        return -1;
    }

    free(real);
    free(imag);

    return 0;
}

// 计算 FFT 统计
int fft_compute_statistics(fft_result_t* result)
{
    if (!result || !result->magnitudes || result->n <= 0) {
        return -1;
    }

    int n = result->n;
    double sum = 0, sum_sq = 0, sum_cube = 0, sum_quad = 0;
    double min_val = result->magnitudes[0];
    double max_val = result->magnitudes[0];

    // 排序用于分位数
    double* sorted = (double*)malloc(n * sizeof(double));
    if (!sorted) {
        return -1;
    }

    memcpy(sorted, result->magnitudes, n * sizeof(double));
    qsort(sorted, n, sizeof(double), compare_double);

    for (int i = 0; i < n; i++) {
        double v = result->magnitudes[i];
        sum += v;
        sum_sq += v * v;
        sum_cube += v * v * v;
        sum_quad += v * v * v * v;
        if (v < min_val) min_val = v;
        if (v > max_val) max_val = v;
    }

    double mean = sum / n;
    double variance = (n > 1) ? (sum_sq - n * mean * mean) / (n - 1) : 0;
    if (variance < 0) {
        variance = 0;
    }

    double std = sqrt(variance);

    result->mag_mean = mean;
    result->mag_std = std;
    result->mag_min = min_val;
    result->mag_max = max_val;
    result->mag_median = sorted[n / 2];
    result->mag_q1 = sorted[n / 4];
    result->mag_q3 = sorted[3 * n / 4];

    // 偏度
    if (std > 0) {
        double m3 = (sum_cube / n) - 3 * mean * sum_sq / n + 2 * mean * mean * mean;
        result->mag_skew = m3 / (std * std * std);
    } else {
        result->mag_skew = 0;
    }

    // 峰度
    if (variance > 0) {
        double m4 = (sum_quad / n) - 4 * mean * sum_cube / n
                    + 6 * mean * mean * sum_sq / n - 3 * mean * mean * mean * mean;
        result->mag_kurt = m4 / (variance * variance) - 3;
    } else {
        result->mag_kurt = 0;
    }

    free(sorted);

    return 0;
}

// 获取 Top K 频率
int fft_get_top_k(fft_result_t* result, int k)
{
    if (!result || !result->magnitudes || result->n <= 1 || k <= 0 || k > FFT_MAX_TOP_K) {
        return -1;
    }

    // 初始化
    for (int i = 0; i < k; i++) {
        result->top_k_indices[i] = -1;
        result->top_k_mags[i] = -1;
    }

    // 查找 Top K
    for (int i = 1; i < result->n; i++) {  // 跳过 DC 分量
        double mag = result->magnitudes[i];
        for (int j = 0; j < k; j++) {
            if (mag > result->top_k_mags[j]) {
                // 插入
                for (int l = k - 1; l > j; l--) {
                    result->top_k_indices[l] = result->top_k_indices[l-1];
                    result->top_k_mags[l] = result->top_k_mags[l-1];
                }
                result->top_k_indices[j] = i;
                result->top_k_mags[j] = mag;
                break;
            }
        }
    }

    return 0;
}

// 释放 FFT 结果
void fft_result_destroy(fft_result_t* result)
{
    if (result) {
        if (result->magnitudes) {
            free(result->magnitudes);
            result->magnitudes = NULL;
        }
        if (result->frequencies) {
            free(result->frequencies);
            result->frequencies = NULL;
        }
    }
}

// 计算功率谱密度峰值
double fft_compute_psd_peak(fft_result_t* result)
{
    if (!result || !result->magnitudes || result->n <= 1) {
        return 0;
    }

    double peak = 0;
    for (int i = 1; i < result->n; i++) {  // 跳过 DC
        double psd = result->magnitudes[i] * result->magnitudes[i];
        if (psd > peak) {
            peak = psd;
        }
    }
    return peak;
}
