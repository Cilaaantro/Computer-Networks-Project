/*
 * md5.h - MD5 message digest (RFC 1321), written for this project so the
 * peer builds on macOS and Linux with no external crypto library.
 * Reference: R. Rivest, "The MD5 Message-Digest Algorithm", RFC 1321,
 * https://www.rfc-editor.org/rfc/rfc1321
 */
#ifndef MD5_H
#define MD5_H

#include <cstddef>
#include <cstdint>
#include <string>

class MD5 {
public:
    MD5();
    void update(const void *data, size_t len);
    std::string hexdigest();          // finishes the hash; call once

private:
    void transform(const uint8_t block[64]);
    uint32_t state[4];
    uint64_t bitCount;
    uint8_t buffer[64];
    size_t bufferLen;
};

// MD5 of a whole file as 32 lowercase hex characters, or "" if unreadable.
std::string md5File(const std::string &path);

// MD5 of a string.
std::string md5String(const std::string &s);

#endif
