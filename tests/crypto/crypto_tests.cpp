// ============================================================================
// tests/crypto — (#3038) fcc 加密体系单元测试 (AES-256-GCM[CNG] + Argon2id)
// 独立 main, 不引 gtest, 不接 CMake 主目标(同 compat/pay/i18n 模式)。
// 覆盖: GCM加解密/篡改、Argon2id派生、security.bin头序列化、FCE条目负载、
//       按路径会话(真实ZIP容器探测+解锁+needsPassword+plainEntryBytes)。
// 产物目录 build_pay_tests\crypto_work\(已 gitignore)。
// ============================================================================
// zip_reader.h 的 DEFLATE 分支引用 stb_image 解压符号; 本测试条目恒 STORED,
// 提供空实现满足链接(真实工程由 image_decoder 的 STB_IMAGE_IMPLEMENTATION 提供)。
extern "C" char* stbi_zlib_decode_noheader_malloc(const char*, int, int* outlen) {
    if (outlen) *outlen = 0;
    return nullptr;
}
extern "C" void stbi_image_free(void*) {}

#include "zip_reader.h"   // zipReadEntries/zipExtractFile(容器条目读取)
#include "fcp_crypto.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>
#ifdef _WIN32
#include <direct.h>   // _mkdir
#endif

static int g_pass = 0, g_fail = 0;

#define CHECK(cond) do { \
    if (cond) { ++g_pass; } else { ++g_fail; \
        printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); fflush(stdout); } } while (0)
#define CHECK_EQ(a, b) CHECK((a) == (b))
#define CHECK_EQ_I(a, b) CHECK((int)(a) == (int)(b))
// 字节比较(先比长度: 失败路径下 out 为空, 直接 memcmp 会越界崩溃)
static bool sameBytes(const std::vector<uint8_t>& v, const std::string& s) {
    return v.size() == s.size() && (v.empty() || std::memcmp(v.data(), s.data(), s.size()) == 0);
}

static void CHECK_TRUE(bool c, const char* what) { CHECK(c); if (!c) { printf("   ↳ %s\n", what); fflush(stdout); } }

// ---- 最小 ZIP STORED 写入器(构造 .fcc 形态容器供会话探测) ------------------
static uint32_t crc32buf(const uint8_t* d, size_t n) {
    static uint32_t tab[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            tab[i] = c;
        }
        init = true;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = tab[(c ^ d[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static void putU16(std::vector<uint8_t>& v, uint16_t x) { v.push_back(x & 0xFF); v.push_back(x >> 8); }
static void putU32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(x & 0xFF); v.push_back((x >> 8) & 0xFF); v.push_back((x >> 16) & 0xFF); v.push_back(x >> 24);
}
static void putBytes(std::vector<uint8_t>& v, const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; i++) v.push_back(p[i]);
}

struct ZipItem { std::string name; std::vector<uint8_t> data; };

static bool writeStoredZip(const std::string& path, const std::vector<ZipItem>& items) {
    std::vector<uint8_t> out;
    std::vector<uint32_t> offsets;
    for (auto& it : items) {
        offsets.push_back((uint32_t)out.size());
        uint32_t crc = crc32buf(it.data.data(), it.data.size());
        putU32(out, 0x04034b50u); putU16(out, 20); putU16(out, 0); putU16(out, 0);
        putU16(out, 0); putU16(out, 0x2100);            // time/date(任意合法值)
        putU32(out, crc); putU32(out, (uint32_t)it.data.size()); putU32(out, (uint32_t)it.data.size());
        putU16(out, (uint16_t)it.name.size()); putU16(out, 0);
        putBytes(out, (const uint8_t*)it.name.data(), it.name.size());
        putBytes(out, it.data.data(), it.data.size());
    }
    uint32_t cdOff = (uint32_t)out.size();
    for (size_t i = 0; i < items.size(); i++) {
        const auto& it = items[i];
        uint32_t crc = crc32buf(it.data.data(), it.data.size());
        putU32(out, 0x02014b50u); putU16(out, 20); putU16(out, 20); putU16(out, 0); putU16(out, 0);
        putU16(out, 0); putU16(out, 0x2100);
        putU32(out, crc); putU32(out, (uint32_t)it.data.size()); putU32(out, (uint32_t)it.data.size());
        putU16(out, (uint16_t)it.name.size()); putU16(out, 0); putU16(out, 0);
        putU16(out, 0); putU16(out, 0); putU32(out, 0);
        putU32(out, offsets[i]);
        putBytes(out, (const uint8_t*)it.name.data(), it.name.size());
    }
    uint32_t cdSize = (uint32_t)out.size() - cdOff;
    putU32(out, 0x06054b50u); putU16(out, 0); putU16(out, 0);
    putU16(out, (uint16_t)items.size()); putU16(out, (uint16_t)items.size());
    putU32(out, cdSize); putU32(out, cdOff); putU16(out, 0);
    std::ofstream f(path.c_str(), std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write((const char*)out.data(), (std::streamsize)out.size());
    return f.good();
}

// ============================================================================
// T1 AES-256-GCM: 往返 / 篡改检测 / 空明文 / nonce 独立
// ============================================================================
static void t1_gcm() {
    uint8_t key[fcp::crypto::kKeyLen], nonce[fcp::crypto::kNonceLen];
    for (size_t i = 0; i < fcp::crypto::kKeyLen; i++) key[i] = (uint8_t)(i * 7 + 1);
    for (size_t i = 0; i < fcp::crypto::kNonceLen; i++) nonce[i] = (uint8_t)(i * 13 + 3);
    const std::string plain = "stack.xml content <image w=\"8\" h=\"6\">";

    std::vector<uint8_t> ct;
    uint8_t tag[fcp::crypto::kTagLen];
    CHECK_TRUE(fcp::crypto::aesGcmEncrypt(key, nonce, nullptr, 0,
                                          (const uint8_t*)plain.data(), plain.size(), ct, tag),
               "GCM加密失败");
    CHECK_EQ(ct.size(), plain.size());

    std::vector<uint8_t> back;
    CHECK_TRUE(fcp::crypto::aesGcmDecrypt(key, nonce, nullptr, 0, ct.data(), ct.size(), tag, back),
               "GCM解密失败");
    CHECK(sameBytes(back, plain));

    // AAD 参与认证
    const char* aad = "FCE1";
    std::vector<uint8_t> ctA;
    uint8_t tagA[fcp::crypto::kTagLen];
    CHECK(fcp::crypto::aesGcmEncrypt(key, nonce, (const uint8_t*)aad, 4,
                                     (const uint8_t*)plain.data(), plain.size(), ctA, tagA));
    CHECK_TRUE(!fcp::crypto::aesGcmDecrypt(key, nonce, nullptr, 0, ctA.data(), ctA.size(), tagA, back),
               "AAD不一致却解密成功(认证失效)");
    CHECK_TRUE(fcp::crypto::aesGcmDecrypt(key, nonce, (const uint8_t*)aad, 4, ctA.data(), ctA.size(), tagA, back),
               "AAD一致解密失败");

    // 密文/标签篡改 → 拒绝
    ct[0] ^= 0x01;
    CHECK_TRUE(!fcp::crypto::aesGcmDecrypt(key, nonce, nullptr, 0, ct.data(), ct.size(), tag, back),
               "密文篡改未被检测");
    ct[0] ^= 0x01;
    tag[5] ^= 0x20;
    CHECK_TRUE(!fcp::crypto::aesGcmDecrypt(key, nonce, nullptr, 0, ct.data(), ct.size(), tag, back),
               "标签篡改未被检测");
    tag[5] ^= 0x20;

    // 错误密钥 → 拒绝
    uint8_t badKey[fcp::crypto::kKeyLen];
    memcpy(badKey, key, fcp::crypto::kKeyLen); badKey[0] ^= 0x80;
    CHECK_TRUE(!fcp::crypto::aesGcmDecrypt(badKey, nonce, nullptr, 0, ct.data(), ct.size(), tag, back),
               "错误密钥却解密成功");

    // 空明文往返(条目可能为空)
    std::vector<uint8_t> e0;
    uint8_t t0[fcp::crypto::kTagLen];
    CHECK(fcp::crypto::aesGcmEncrypt(key, nonce, nullptr, 0, (const uint8_t*)"", 0, e0, t0));
    CHECK_EQ(e0.size(), 0u);
    std::vector<uint8_t> b0;
    CHECK_TRUE(fcp::crypto::aesGcmDecrypt(key, nonce, nullptr, 0, e0.data(), e0.size(), t0, b0),
               "空明文解密失败");
    CHECK_EQ(b0.size(), 0u);

    // randBytes 产出非零且互不相同
    uint8_t r1[16], r2[16];
    CHECK(fcp::crypto::randBytes(r1, 16));
    CHECK(fcp::crypto::randBytes(r2, 16));
    CHECK(std::memcmp(r1, r2, 16) != 0);
}

// ============================================================================
// T2 Argon2id: 确定性 / salt与参数敏感性
// ============================================================================
static void t2_derive() {
    uint8_t salt[fcp::crypto::kSaltLen];
    for (size_t i = 0; i < fcp::crypto::kSaltLen; i++) salt[i] = (uint8_t)(i + 1);
    uint8_t k1[32], k2[32], k3[32], k4[32];
    CHECK_TRUE(fcp::crypto::deriveKey("correct horse", salt, 1, 1024, 1, k1), "派生失败");
    CHECK_TRUE(fcp::crypto::deriveKey("correct horse", salt, 1, 1024, 1, k2), "派生失败");
    CHECK(std::memcmp(k1, k2, 32) == 0);                       // 确定性
    CHECK_TRUE(fcp::crypto::deriveKey("Correct horse", salt, 1, 1024, 1, k3), "派生失败");
    CHECK(std::memcmp(k1, k3, 32) != 0);                       // 密码敏感
    uint8_t salt2[fcp::crypto::kSaltLen]; memcpy(salt2, salt, 16); salt2[0] ^= 1;
    CHECK_TRUE(fcp::crypto::deriveKey("correct horse", salt2, 1, 1024, 1, k4), "派生失败");
    CHECK(std::memcmp(k1, k4, 32) != 0);                       // salt敏感
    CHECK_TRUE(!fcp::crypto::deriveKey("", salt, 1, 1024, 1, k1), "空密码应拒绝(防误设)");
}

// ============================================================================
// T3 security.bin: build/parse 往返 + 坏数据拒绝
// ============================================================================
static void t3_security_header() {
    fcp::crypto::DocSecurity sec;
    sec.readOnly = true;
    sec.fullEnc = true;
    sec.tCost = 2; sec.mCostKiB = 2048; sec.pCost = 2;
    for (size_t i = 0; i < fcp::crypto::kSaltLen; i++) sec.master.salt[i] = (uint8_t)(i + 11);
    for (size_t i = 0; i < fcp::crypto::kNonceLen; i++) sec.master.vNonce[i] = (uint8_t)(i + 3);
    for (size_t i = 0; i < fcp::crypto::kTagLen; i++) sec.master.vTag[i] = (uint8_t)(i + 7);
    int s1 = sec.allocSlot();
    int s2 = sec.allocSlot();
    CHECK_EQ(s1, 1); CHECK_EQ(s2, 2);
    for (size_t i = 0; i < fcp::crypto::kSaltLen; i++) sec.slots[0].salt[i] = (uint8_t)(i + 40);
    for (size_t i = 0; i < fcp::crypto::kTagLen; i++) sec.slots[1].vTag[i] = (uint8_t)(i + 90);
    CHECK_TRUE(sec.hasMaster(), "hasMaster判定错误");
    CHECK(sec.findSlot(0) != nullptr);
    CHECK(sec.findSlot(1) != nullptr);
    CHECK(sec.findSlot(3) == nullptr);

    std::vector<uint8_t> bytes;
    fcp::crypto::buildSecurity(sec, bytes);
    CHECK(bytes.size() >= 5 + 12 + 16 + 12 + 16);
    fcp::crypto::DocSecurity out;
    CHECK_TRUE(fcp::crypto::parseSecurity(bytes.data(), bytes.size(), out), "解析自身产物失败");
    CHECK(out.readOnly == true && out.fullEnc == true);
    CHECK_EQ_I((int)out.tCost, 2); CHECK_EQ_I((int)out.mCostKiB, 2048); CHECK_EQ_I((int)out.pCost, 2);
    CHECK(std::memcmp(out.master.salt, sec.master.salt, fcp::crypto::kSaltLen) == 0);
    CHECK(std::memcmp(out.master.vNonce, sec.master.vNonce, fcp::crypto::kNonceLen) == 0);
    CHECK(std::memcmp(out.master.vTag, sec.master.vTag, fcp::crypto::kTagLen) == 0);
    CHECK_EQ_I((int)out.slots.size(), 2);
    CHECK_EQ_I(out.slots[0].id, 1); CHECK_EQ_I(out.slots[1].id, 2);
    CHECK(std::memcmp(out.slots[0].salt, sec.slots[0].salt, fcp::crypto::kSaltLen) == 0);
    CHECK(std::memcmp(out.slots[1].vTag, sec.slots[1].vTag, fcp::crypto::kTagLen) == 0);
    CHECK_TRUE(out.hasMaster(), "往返后hasMaster丢失");

    // 坏数据: 空/短/魔数错
    CHECK(!fcp::crypto::parseSecurity(nullptr, 0, out));
    CHECK(!fcp::crypto::parseSecurity(bytes.data(), 4, out));
    std::vector<uint8_t> bad = bytes; bad[0] = 'X';
    CHECK_TRUE(!fcp::crypto::parseSecurity(bad.data(), bad.size(), out), "坏魔数被接受");
    std::vector<uint8_t> trunc = bytes; trunc.resize(bytes.size() - 5);
    CHECK_TRUE(!fcp::crypto::parseSecurity(trunc.data(), trunc.size(), out), "截断被接受(应长度校验)");
}

// ============================================================================
// T4 FCE 条目负载: 加密/探测/槽号/解密 / 缺密钥 / 明文透传
// ============================================================================
static void t4_entry_payload() {
    uint8_t key[fcp::crypto::kKeyLen], key2[fcp::crypto::kKeyLen];
    CHECK(fcp::crypto::randBytes(key, fcp::crypto::kKeyLen));
    CHECK(fcp::crypto::randBytes(key2, fcp::crypto::kKeyLen));

    const std::string pngLike = "\x89PNG\r\n\x1a\n fake layer payload bytes 0123456789";
    std::vector<uint8_t> enc = fcp::crypto::encryptEntryPayload(key, 1,
                                                               (const uint8_t*)pngLike.data(), pngLike.size());
    CHECK_EQ(enc.size(), pngLike.size() + 6 + fcp::crypto::kNonceLen + fcp::crypto::kTagLen);
    CHECK_TRUE(fcp::crypto::isEncryptedPayload(enc.data(), enc.size()), "FCE魔数探测失败");
    CHECK_EQ_I(fcp::crypto::payloadSlot(enc.data(), enc.size()), 1);
    CHECK_TRUE(!fcp::crypto::isEncryptedPayload((const uint8_t*)pngLike.data(), pngLike.size()),
               "明文误判为加密");
    CHECK_EQ_I(fcp::crypto::payloadSlot((const uint8_t*)pngLike.data(), pngLike.size()), -1);

    std::map<int, std::array<uint8_t, fcp::crypto::kKeyLen>> keys;
    std::array<uint8_t, fcp::crypto::kKeyLen> arr; memcpy(arr.data(), key, fcp::crypto::kKeyLen);
    keys[1] = arr;

    std::vector<uint8_t> plain;
    bool missing = true;
    CHECK_TRUE(fcp::crypto::decryptEntryPayload(enc.data(), enc.size(), keys, plain, &missing), "解密失败");
    CHECK_TRUE(!missing, "不该报缺密钥");
    CHECK(sameBytes(plain, pngLike));

    // 缺该槽密钥
    std::map<int, std::array<uint8_t, fcp::crypto::kKeyLen>> none;
    missing = false;
    CHECK_TRUE(!fcp::crypto::decryptEntryPayload(enc.data(), enc.size(), none, plain, &missing),
               "缺密钥却报成功");
    CHECK_TRUE(missing, "缺密钥未报outMissingKey(无法弹密码框)");

    // 密钥错(认证失败): missing应为false
    std::map<int, std::array<uint8_t, fcp::crypto::kKeyLen>> wrong;
    std::array<uint8_t, fcp::crypto::kKeyLen> arr2; memcpy(arr2.data(), key2, fcp::crypto::kKeyLen);
    wrong[1] = arr2;
    missing = true;
    CHECK_TRUE(!fcp::crypto::decryptEntryPayload(enc.data(), enc.size(), wrong, plain, &missing),
               "错误密钥却报成功");
    CHECK_TRUE(!missing, "错误密钥被误报为缺密钥");

    // 篡改密文 → 拒绝
    std::vector<uint8_t> tampered = enc; tampered[tampered.size() - 20] ^= 0x40;
    missing = true;
    CHECK_TRUE(!fcp::crypto::decryptEntryPayload(tampered.data(), tampered.size(), keys, plain, &missing),
               "篡改密文未被检测");

    // 不同槽号编码可区分
    std::vector<uint8_t> enc0 = fcp::crypto::encryptEntryPayload(key, 0,
                                                                 (const uint8_t*)pngLike.data(), pngLike.size());
    CHECK_EQ_I(fcp::crypto::payloadSlot(enc0.data(), enc0.size()), 0);

    // plainEntryBytes: 无会话路径明文透传
    std::string fakePath = "no_such_file.fcc";
    std::vector<uint8_t> passOut;
    CHECK_TRUE(fcp::crypto::plainEntryBytes(fakePath, (const uint8_t*)pngLike.data(), pngLike.size(), passOut),
               "明文条目透传失败");
    CHECK_EQ(passOut.size(), pngLike.size());
}

// ============================================================================
// T5 会话 + 真实容器: security.bin 探测 / 解锁 / needsPassword / 解密读条目
// ============================================================================
static void t5_session_container() {
    std::string work = "build_pay_tests\\crypto_work\\enc_test.fcc";
    std::string dir = "build_pay_tests\\crypto_work";
#ifdef _WIN32
    _mkdir(dir.c_str());
#endif
    const std::string path = work;

    // 主密码入会话(降低KDF档位让单测快速) + fullEnc + 一个图层槽
    fcp::crypto::clearSession(path);
    fcp::crypto::DocSecurity seed;
    seed.tCost = 1; seed.mCostKiB = 1024; seed.pCost = 1;
    fcp::crypto::setDocSecurity(path, seed);
    std::string err;
    CHECK_TRUE(fcp::crypto::setSlotPassword(path, 0, "s3cret-master", err), "设定主密码失败");
    int slot = -1;
    CHECK_TRUE(fcp::crypto::setSlotPassword(path, -1, "layer-pw", err, &slot), "设定图层槽失败");
    CHECK_EQ_I(slot, 1);
    fcp::crypto::DocSecurity sec;
    CHECK_TRUE(fcp::crypto::getDocSecurity(path, sec), "取会话安全头失败");
    sec.fullEnc = true;
    fcp::crypto::setDocSecurity(path, sec);

    // 图层像素条目加密(slot1), stack.xml加密(slot0)
    uint8_t k0[fcp::crypto::kKeyLen], k1[fcp::crypto::kKeyLen];
    CHECK_TRUE(fcp::crypto::sessionKeyFor(path, 0, k0), "主槽密钥缺失");
    CHECK_TRUE(fcp::crypto::sessionKeyFor(path, 1, k1), "图层槽密钥缺失");
    const std::string stack = "<image w=\"8\" h=\"6\" fcc_version=\"2\"/>";
    const std::string px = "\x89PNG fake pixels";
    auto stackEnc = fcp::crypto::encryptEntryPayload(k0, 0, (const uint8_t*)stack.data(), stack.size());
    auto pxEnc = fcp::crypto::encryptEntryPayload(k1, 1, (const uint8_t*)px.data(), px.size());

    std::vector<uint8_t> secBytes;
    fcp::crypto::getDocSecurity(path, sec);
    fcp::crypto::buildSecurity(sec, secBytes);

    CHECK_TRUE(writeStoredZip(path, {
        {"mimetype", {'i','m','a','g','e','/','x','-','f','c','p'}},
        {fcp::crypto::kSecurityEntry, secBytes},
        {"stack.xml", stackEnc},
        {"data/layer1.png", pxEnc},
    }), "写测试容器失败");

    // 模拟"重新打开文件": 清会话 → 从磁盘探测
    fcp::crypto::clearSession(path);
    fcp::crypto::DocSecurity dsec;
    CHECK_TRUE(fcp::crypto::loadDocSecurity(path, &dsec), "磁盘security.bin探测失败");
    CHECK_TRUE(dsec.fullEnc && dsec.hasMaster(), "磁盘安全头内容不符");
    CHECK_EQ_I((int)dsec.slots.size(), 1);
    CHECK_EQ_I(dsec.tCost, 1); CHECK_EQ_I(dsec.mCostKiB, 1024);

    CHECK_TRUE(fcp::crypto::needsPassword(path), "fullEnc未解锁应要求密码");
    std::vector<uint8_t> plain;
    bool missing = false;
    CHECK_TRUE(!fcp::crypto::plainEntryBytes(path, stackEnc.data(), stackEnc.size(), plain),
               "未解锁却解密成功");

    // 错误密码 → 失败且给出可i18n的错误串
    err.clear();
    CHECK_TRUE(!fcp::crypto::unlockPassword(path, "wrong-pw", 0, err), "错误密码却解锁成功");
    CHECK_TRUE(!err.empty(), "错误密码未返回错误说明");

    // 正确主密码 → 解锁 + stack.xml解密 + needsPassword复位
    err.clear();
    CHECK_TRUE(fcp::crypto::unlockPassword(path, "s3cret-master", 0, err), "正确主密码解锁失败");
    CHECK_TRUE(err.empty(), "解锁成功却返回错误串");
    CHECK_TRUE(fcp::crypto::isSlotUnlocked(path, 0), "解锁状态未记录");
    CHECK_TRUE(!fcp::crypto::needsPassword(path), "主槽已解锁仍要求密码");
    CHECK_TRUE(fcp::crypto::plainEntryBytes(path, stackEnc.data(), stackEnc.size(), plain),
               "解锁后stack.xml解密失败");
    CHECK(sameBytes(plain, stack));

    // 图层槽仍未解锁 → 图层条目解密失败(不产出明文; 不拦整档打开)
    CHECK_TRUE(!fcp::crypto::plainEntryBytes(path, pxEnc.data(), pxEnc.size(), plain), "图层槽未解锁却解密");
    CHECK_TRUE(plain.empty(), "图层条目未解锁却产出明文");
    CHECK_TRUE(fcp::crypto::unlockPassword(path, "layer-pw", 1, err), "图层槽密码解锁失败");
    CHECK_TRUE(fcp::crypto::plainEntryBytes(path, pxEnc.data(), pxEnc.size(), plain), "图层槽解锁后解密失败");
    CHECK(sameBytes(plain, px));

    // 保存后落盘对齐: markSaved → 重探测(salt未变→密钥保留, 免重输)
    fcp::crypto::markSaved(path);
    CHECK_TRUE(fcp::crypto::loadDocSecurity(path, &dsec), "markSaved后探测失败");
    CHECK_TRUE(fcp::crypto::isSlotUnlocked(path, 0) && fcp::crypto::isSlotUnlocked(path, 1),
               "重探测后已解锁密钥未保留(salt匹配应保留)");

    // 另存为: 会话转移免重输密码
    std::string copyPath = "build_pay_tests\\crypto_work\\enc_copy.fcc";
    CHECK_TRUE(writeStoredZip(copyPath, {
        {"mimetype", {'i','m','a','g','e','/','x','-','f','c','p'}},
        {fcp::crypto::kSecurityEntry, secBytes},
        {"stack.xml", stackEnc},
    }), "写另存副本失败");
    fcp::crypto::transferSession(path, copyPath);
    CHECK_TRUE(fcp::crypto::plainEntryBytes(copyPath, stackEnc.data(), stackEnc.size(), plain),
               "另存为会话转移后密钥不可用");
    CHECK(sameBytes(plain, stack));

    // 移除主密码: fullEnc复位 + needsPassword false
    fcp::crypto::removeSlotPassword(path, 0);
    fcp::crypto::DocSecurity rsec;
    CHECK_TRUE(fcp::crypto::getDocSecurity(path, rsec), "移除后取头失败");
    CHECK_TRUE(!rsec.fullEnc && !rsec.hasMaster(), "移除主槽未复位fullEnc/hasMaster");
    CHECK_TRUE(!fcp::crypto::isSlotUnlocked(path, 0), "移除后主槽密钥仍在");

    // 无 security.bin 的普通容器: loadDocSecurity false / needsPassword false
    std::string plainPath = "build_pay_tests\\crypto_work\\plain.fcc";
    CHECK_TRUE(writeStoredZip(plainPath, {
        {"mimetype", {'i','m','a','g','e','/','x','-','f','c','p'}},
        {"stack.xml", {(const uint8_t*)stack.data(), (const uint8_t*)stack.data() + stack.size()}},
    }), "写普通容器失败");
    fcp::crypto::clearSession(plainPath);
    CHECK_TRUE(!fcp::crypto::loadDocSecurity(plainPath, &dsec), "无加密头却报存在");
    CHECK_TRUE(!fcp::crypto::needsPassword(plainPath), "普通文件误报需密码");
    // 非.fcc扩展名零开销
    CHECK_TRUE(!fcp::crypto::needsPassword("build_pay_tests\\crypto_work\\plain.png"), "非fcc误判");
}

// ============================================================================
// --make-fixture in.fcc out.fcc password — 把明文.fcc产成FCE1(slot0)全加密档
// (E2E冒烟输入: FanSeeSee.exe打开此档须弹密码框; security.bin头低KDF档位秒级)
// ============================================================================
static std::vector<uint8_t> readFileAll(const std::string& path) {
    std::ifstream f(path.c_str(), std::ios::binary);
    if (!f) return {};
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

static int makeFixture(const std::string& inPath, const std::string& outPath, const std::string& pw) {
    auto data = readFileAll(inPath);
    if (data.empty()) { printf("fixture: 读不到 %s\n", inPath.c_str()); return 2; }
    auto entries = zipReadEntries(data.data(), data.size());
    if (entries.empty() || entries[0].name != "mimetype") { printf("fixture: 非.fcc容器\n"); return 2; }
    fcp::crypto::clearSession(outPath);
    fcp::crypto::DocSecurity seed;
    seed.tCost = 1; seed.mCostKiB = 1024; seed.pCost = 1;
    fcp::crypto::setDocSecurity(outPath, seed);
    std::string err;
    if (!fcp::crypto::setSlotPassword(outPath, 0, pw, err)) { printf("fixture: 设密码失败 %s\n", err.c_str()); return 2; }
    fcp::crypto::DocSecurity sec;
    fcp::crypto::getDocSecurity(outPath, sec);
    sec.fullEnc = true; sec.readOnly = false;
    fcp::crypto::setDocSecurity(outPath, sec);
    uint8_t k[fcp::crypto::kKeyLen];
    if (!fcp::crypto::sessionKeyFor(outPath, 0, k)) { printf("fixture: 取不到主密钥\n"); return 2; }
    std::vector<ZipItem> items;
    items.push_back({"mimetype", zipExtractFile(data.data(), data.size(), entries[0])});
    std::vector<uint8_t> secBytes;
    fcp::crypto::buildSecurity(sec, secBytes);
    items.push_back({fcp::crypto::kSecurityEntry, secBytes});
    for (size_t i = 1; i < entries.size(); i++) {
        const auto& e = entries[i];
        if (e.name == fcp::crypto::kSecurityEntry) continue;
        auto raw = zipExtractFile(data.data(), data.size(), e);
        items.push_back({e.name, fcp::crypto::encryptEntryPayload(k, 0, raw.data(), raw.size())});
    }
    if (!writeStoredZip(outPath, items)) { printf("fixture: 写档失败\n"); return 2; }
    printf("fixture: %s → %s (%zu 条目全加密, 密码=%s)\n", inPath.c_str(), outPath.c_str(),
           items.size(), pw.c_str());
    fcp::crypto::clearSession(outPath);
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 5 && std::strcmp(argv[1], "--make-fixture") == 0)
        return makeFixture(argv[2], argv[3], argv[4]);
    printf("T1 gcm\n"); fflush(stdout); t1_gcm();
    printf("T2 derive\n"); fflush(stdout); t2_derive();
    printf("T3 security\n"); fflush(stdout); t3_security_header();
    printf("T4 entry\n"); fflush(stdout); t4_entry_payload();
    printf("T5 session\n"); fflush(stdout); t5_session_container();
    printf("crypto tests: %d passed, %d failed\n", g_pass, g_fail);
    fflush(stdout);
    return g_fail ? 1 : 0;
}
