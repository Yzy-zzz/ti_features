#ifndef MEMORY_POOL_H_
#define MEMORY_POOL_H_

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "circular_buffer.h"

// 前几级沿用原池大小。统计函数使用 int 作为数组长度，禁止扩容后窄化溢出。
static inline unsigned int next_sequence_capacity(unsigned int current, unsigned int limit)
{
    const unsigned int maximum = limit && limit < INT_MAX ? limit : INT_MAX;
    if (current >= maximum) return current;
    unsigned int next;
    if (current < 64) next = 64;
    else if (current < 256) next = 256;
    else if (current < 1000) next = 1000;
    else if (current < 5000) next = 5000;
    else next = current > INT_MAX / 2 ? INT_MAX : current * 2;
    return next < maximum ? next : maximum;
}

// 同一份布局先计算大小，再绑定新内存。第一遍不改变任何指针，申请失败时旧池仍有效。
class FlowLayout {
public:
    explicit FlowLayout(unsigned char* data = NULL) : data_(data), bytes_(0) {}

    size_t bytes() const { return bytes_; }

    template<typename T>
    void array(T*& ptr, size_t capacity, size_t used)
    {
        const size_t pad = (alignof(T) - bytes_ % alignof(T)) % alignof(T);
        if (pad > SIZE_MAX - bytes_ || capacity > (SIZE_MAX - bytes_ - pad) / sizeof(T)) {
            bytes_ = SIZE_MAX;
            return;
        }
        bytes_ += pad;
        if (data_) {
            T* dest = reinterpret_cast<T*>(data_ + bytes_);
            if (used) memcpy(dest, ptr, used * sizeof(T));
            ptr = dest;
        }
        bytes_ += capacity * sizeof(T);
    }

    template<typename T>
    void sequence(circular_buffer_t& seq, unsigned int capacity)
    {
        // 每包写入前统一扩容或停止采集，序列始终从下标 0 开始，不会回绕。
        T* ptr = static_cast<T*>(seq.data);
        array(ptr, capacity, seq.count);
        if (data_) {
            seq.data = ptr;
            seq.elem_size = sizeof(T);
            seq.capacity = capacity;
            seq.head = seq.count;
            seq.tail = 0;
            seq.is_full = 0;
        }
    }

private:
    unsigned char* data_;
    size_t bytes_;
};

#endif /* MEMORY_POOL_H_ */
