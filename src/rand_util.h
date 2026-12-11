// rand_util.h — 统一随机源 (#3319, refine3 项22)
// 收敛散点 rand() 调用: mt19937 线程局部引擎(免 srand 全局状态)。
// u32()=全32位均匀整数; unit()=[0,1]均匀浮点(原 rand()/RAND_MAX 语义)。
#pragma once
#include <cstdint>
#include <random>

namespace frand {

inline uint32_t u32() {
    static thread_local std::mt19937 eng{std::random_device{}()};
    return eng();
}

inline float unit() { return (float)(u32() >> 8) * (1.0f / 16777215.0f); }

} // namespace frand