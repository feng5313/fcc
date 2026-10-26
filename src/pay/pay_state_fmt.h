#pragma once

#include <cstdint>
#include <cstddef>

namespace payfmt {

inline constexpr uint8_t  kMagic[4]  = { 'F', 'P', 'Y', '1' };
// v2（2026-10-20）：删除崩溃报告奖励/加星奖励字段；新增捐赠暂停计费字段
// （permFree/pauseFrom/pauseUntil）。旧版 blob 按版本拒绝后重建
inline constexpr uint32_t kStateVersion = 2;
inline constexpr size_t   kMacLen = 32;
inline constexpr size_t   kIvLen  = 12;
inline constexpr size_t   kTagLen = 16;
inline constexpr size_t   kHdrLen = kMacLen + sizeof(kMagic) + sizeof(uint32_t) + kIvLen;

inline constexpr char     kHkdfSalt[] = "fcc-pay-v1";
inline constexpr char     kHkdfInfo[] = "state";
inline constexpr size_t   kMasterKeyLen = 32;

inline constexpr size_t   kHwidLen = 16;
inline constexpr size_t   kPlainSize =
    4 +
    kHwidLen +
    8 * 14 +
    4 +
    8;

namespace off {
inline constexpr size_t ver         = 0;
inline constexpr size_t hw          = 4;
inline constexpr size_t inst        = 20;
inline constexpr size_t anchor      = 28;
inline constexpr size_t unl         = 36;
inline constexpr size_t delSec      = 44;
inline constexpr size_t paidCents   = 52;
inline constexpr size_t oweCents    = 60;
inline constexpr size_t counter     = 68;
inline constexpr size_t spareLastTry = 76;    // 遗留占位槽（原礼遇计时，机制已按风主令移除）
inline constexpr size_t chFail      = 84;
inline constexpr size_t permFree    = 92;   // 捐赠>2年：本机本账户永久停止计费
inline constexpr size_t pauseFrom   = 100;  // 暂停计费起点（计费冻结基准）
inline constexpr size_t pauseUntil  = 108;  // 暂停结束（期满豁免跨度；permFree=0）
inline constexpr size_t updLastCheck = 116;
inline constexpr size_t lastRun     = 124;
inline constexpr size_t spareGrants = 132;    // 遗留占位槽（原奖励计数），布局不变
inline constexpr size_t reserved    = 136;
static_assert(reserved + 8 == kPlainSize, "payfmt layout mismatch");
}

inline constexpr size_t kBlobSize = kHdrLen + kPlainSize + kTagLen;

}
