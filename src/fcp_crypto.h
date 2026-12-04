#pragma once
// ============================================================================
// fcp_crypto.h — (#3038) FCP 加密体系核心 (AES-256-GCM + Argon2id)
//
// 技术选型:
//   AEAD: AES-256-GCM — Windows CNG (bcrypt, 系统级实现, AES-NI硬件加速;
//         fcc.exe 已链 bcrypt.lib)
//   KDF:  Argon2id — 3rd/argon2 (phc-winner-argon2 参考实现, RFC 9106)
//         默认参数 t=3 / m=64MiB / p=1 (OWASP Argon2id 推荐档)
//   随机: BCryptGenRandom (RDW_RAW) — nonce/salt/密钥生成
//
// 容器条目级加密 (保持渐进定点读可行, #15378):
//   ZIP 结构(中央目录/条目名)明文, 条目**数据**按需加解密。
//   加密条目负载格式 "FCE1":
//     [0..3]  magic 'F''C''E'\x01      — 魔数识别(未开密码也能判定"已加密")
//     [4]     u8 条目格式版本=1
//     [5]     u8 密钥槽 id (0=文档主密钥; >=1=图层密钥槽, 见 security.bin)
//     [6..17] nonce[12]                — GCM 标准 nonce, 每条目独立随机
//     [18.. ] ciphertext               — 与明文等长
//     尾部    tag[16]                  — GCM 认证标签(CNG decrypt 校验)
//   ZIP CRC32 = 加密后负载的 CRC (zip_reader 校验照常通过)。
//
// 文档安全头 "security.bin" (明文条目, 头部格式 "FCS1"):
//     [0..3] magic 'F''C''S'\x01, [4] u8 版本=1
//     [5] flags u8: bit0=只读模式(#15380) bit1=原生全加密(#15379)
//     KDF参数: t_cost u32 / m_cost u32(KiB) / p_cost u32
//     主密钥槽(id=0): salt[16] + verifier nonce[12] + verifier tag[16]
//     slotCount u8; 每槽: id u8 + salt[16] + verifier nonce[12] + tag[16]
//   verifier = GCM(key, vNonce, AAD="FCC-VERIFY", 明文=空) 的16字节标签:
//   密码对错验证只需一次空数据认证解密(免解密大条目/免全档扫描; AAD做域分隔)。
//   图层加密(#15382): stack.xml <layer fcc_enc="槽id">; 该层像素条目以
//   FCE1(slot) 加密; 组/帧/页面图层=多选批量应用(共享动画序列条目时
//   整个序列条目一并加密, 引用该条目的全部帧层同步锁定)。
//
// 会话密钥缓存: 按文件路径 (派生密钥驻留内存, salt 变更即失效),
//   解码后台线程经 plainEntryBytes() 取密钥解密; 主线程负责密码 UI。
// ============================================================================
#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace fcp {
namespace crypto {

// ---- 常量 ------------------------------------------------------------------
extern const uint8_t kEntryMagic[4];   // 'F''C''E'\x01
extern const uint8_t kSecMagic[4];     // 'F''C''S'\x01
constexpr uint8_t kCryptoFormatVer = 1;
constexpr size_t kKeyLen = 32, kSaltLen = 16, kNonceLen = 12, kTagLen = 16;
// 容器安全头条目名(明文, 非mimetype后第二条)
constexpr const char* kSecurityEntry = "security.bin";
// Argon2id 默认参数(写入 security.bin)
constexpr uint32_t kArgon2T = 3, kArgon2M = 65536 /*KiB*/, kArgon2P = 1;

// ---- AES-256-GCM (CNG) -----------------------------------------------------
// out=inLen字节; tag=16字节认证标签
bool aesGcmEncrypt(const uint8_t key[kKeyLen], const uint8_t nonce[kNonceLen],
                   const uint8_t* aad, size_t aadLen,
                   const uint8_t* in, size_t inLen,
                   std::vector<uint8_t>& out, uint8_t tag[kTagLen]);
// 认证失败(密码错/篡改)返回 false
bool aesGcmDecrypt(const uint8_t key[kKeyLen], const uint8_t nonce[kNonceLen],
                   const uint8_t* aad, size_t aadLen,
                   const uint8_t* in, size_t inLen, const uint8_t tag[kTagLen],
                   std::vector<uint8_t>& out);

// 密码学随机字节(失败返回false)
bool randBytes(uint8_t* out, size_t n);

// ---- Argon2id 密钥派生 -----------------------------------------------------
bool deriveKey(const std::string& password, const uint8_t salt[kSaltLen],
               uint32_t tCost, uint32_t mCostKiB, uint32_t pCost,
               uint8_t out[kKeyLen]);

// ---- 文档安全头 ------------------------------------------------------------
struct KeySlot {
    int id = 0;                        // 0=主密钥槽, >=1=图层密钥槽
    uint8_t salt[kSaltLen] = {};
    uint8_t vNonce[kNonceLen] = {};    // verifier nonce
    uint8_t vTag[kTagLen] = {};        // verifier tag
};
struct DocSecurity {
    bool readOnly = false;             // 只读模式(flag bit0)
    bool fullEnc = false;              // 原生全加密(flag bit1)
    uint32_t tCost = kArgon2T, mCostKiB = kArgon2M, pCost = kArgon2P;
    KeySlot master;                    // id=0 (主密码存在=此槽有效)
    std::vector<KeySlot> slots;        // id>=1 (图层加密槽)
    bool hasMaster() const;            // salt非全零即已设主密码
    int allocSlot();                   // 返回新槽id(max+1, 起始1)并登记
    const KeySlot* findSlot(int id) const;
};
bool parseSecurity(const uint8_t* data, size_t len, DocSecurity& out);
void buildSecurity(const DocSecurity& sec, std::vector<uint8_t>& out);

// ---- 条目负载加解密 --------------------------------------------------------
// FCE1魔数探测(与是否有密钥无关, 未解锁也能识别"此条目已加密")
bool isEncryptedPayload(const uint8_t* data, size_t len);
int payloadSlot(const uint8_t* data, size_t len);   // 非加密/格式错=-1
// key=槽密钥; 输出FCE1负载(含随机nonce)
std::vector<uint8_t> encryptEntryPayload(const uint8_t key[kKeyLen], int slotId,
                                         const uint8_t* plain, size_t len);
// keys=会话已解锁槽; outMissingKey=true→需密码; false+返回false→认证失败(篡改)
bool decryptEntryPayload(const uint8_t* data, size_t len,
                         const std::map<int, std::array<uint8_t, kKeyLen>>& keys,
                         std::vector<uint8_t>& outPlain,
                         bool* outMissingKey = nullptr);

// ---- 会话(按路径; 线程安全) ------------------------------------------------
// 读磁盘 security.bin → 建/刷新会话(外部改写自动重载, salt未变的槽保留密钥)。
// 返回 true=文件存在有效加密体系; false=无security.bin(普通文件)或读失败。
bool loadDocSecurity(const std::string& path, DocSecurity* outSec = nullptr);
// 会话内当前安全头(须先loadDocSecurity; 无会话返回false)
bool getDocSecurity(const std::string& path, DocSecurity& outSec);
// 更新会话安全头(UI设定变更即时生效: 设密码/加密开关/图层槽增删),
// salt/verifier未变的已解锁槽保留密钥
void setDocSecurity(const std::string& path, const DocSecurity& sec);
bool isSlotUnlocked(const std::string& path, int slotId);
bool sessionKeyFor(const std::string& path, int slotId, uint8_t out[kKeyLen]);
// 派生密钥并校验verifier(阻塞≈0.2-0.5s); 成功=密钥入会话缓存。
// err输出错误说明(中文, 调用方_()i18n包装)
bool unlockPassword(const std::string& path, const std::string& password,
                    int slotId, std::string& err);
// 设定新密码→生成salt/verifier写入会话安全头对应槽并缓存密钥(不落盘,
// 保存时随security.bin写出)。slotId=0主槽; >=1图层槽(自动分配则传-1, 返回实际id)
bool setSlotPassword(const std::string& path, int slotId,
                     const std::string& password, std::string& err,
                     int* outSlotId = nullptr);
// 移除某槽密码(会话内; 保存时反映到security.bin)
void removeSlotPassword(const std::string& path, int slotId);
// 快速判定"当前需要密码输入": 有加密体系且存在会话未解锁的必需槽
bool needsPassword(const std::string& path);
// 该路径会话是否存在(编辑器/看图已建立)
bool hasSession(const std::string& path);
void clearSession(const std::string& path);
// 另存为: 源路径会话(安全头+已解锁密钥)转移到新路径 — 免重复输入密码;
// probed复位, 下次探测以新文件磁盘头为准(salt未变的槽保留密钥)
void transferSession(const std::string& from, const std::string& to);

// ---- 读侧解密助手 ----------------------------------------------------------
// ZIP条目原始字节 → 明文: 非加密透传true; FCE且槽已解锁→解密true;
// FCE且需密码/认证失败→false(调用方据此跳过该层或整体失败)
bool plainEntryBytes(const std::string& path, const uint8_t* data, size_t len,
                     std::vector<uint8_t>& outPlain);

// ---- 写侧加密助手 ----------------------------------------------------------
// 编辑器保存完成(文件已按会话安全头重写): 清除"待保存"标记, 下次探测
// 以磁盘为准重建会话头(密钥按salt保留)。
void markSaved(const std::string& path);

}  // namespace crypto
}  // namespace fcp
