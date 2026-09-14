#pragma once

#include <cstdint>
#include <cstddef>

namespace payfmt {

inline constexpr uint8_t  kMagic[4]  = { 'F', 'P', 'Y', '1' };
inline constexpr uint32_t kStateVersion = 1;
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
    16 +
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
inline constexpr size_t exemptLastTry = 76;
inline constexpr size_t chFail      = 84;
inline constexpr size_t rewardIssueUntil = 92;
inline constexpr size_t rewardStarUntil  = 100;
inline constexpr size_t updLastCheck = 108;
inline constexpr size_t lastRun     = 116;
inline constexpr size_t frzFrom     = 124;
inline constexpr size_t exemptGrants = 132;
inline constexpr size_t issueFp     = 136;
inline constexpr size_t reserved    = 152;
static_assert(reserved + 8 == kPlainSize, "payfmt layout mismatch");
}

inline constexpr size_t kBlobSize = kHdrLen + kPlainSize + kTagLen;

}
