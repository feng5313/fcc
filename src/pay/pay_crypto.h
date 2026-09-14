#pragma once

#include <cstdint>
#include <cstddef>
#include <string>

namespace paycrypto {

void sha256(const uint8_t* data, size_t len, uint8_t out[32]);

void hmacSha256(const uint8_t* key, size_t keyLen,
                const uint8_t* data, size_t dataLen, uint8_t out[32]);

void hkdfSha256(const uint8_t* ikm, size_t ikmLen,
                const uint8_t* salt, size_t saltLen,
                const uint8_t* info, size_t infoLen,
                uint8_t* out, size_t outLen);

bool aesGcm(const uint8_t key[32], const uint8_t iv[12],
            const uint8_t* aad, size_t aadLen,
            const uint8_t* in, size_t inLen,
            uint8_t* out, uint8_t tag[16], bool enc);

bool randBytes(uint8_t* buf, size_t len);

std::string hwidMaterial();

void hwidFingerprint(uint8_t out[16]);

std::string toHex(const uint8_t* data, size_t len);

}
