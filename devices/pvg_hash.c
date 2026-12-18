/* The change detector behind the IOSurface copy (see devices/pvg_hash.h). Kept
   out of pvg_metal.m so it needs no Metal to build or to test. */
#include "pvg_hash.h"

#include <string.h>
#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>

static inline uint64_t mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    return x;
}
#endif

/* Change detection over every byte. Eight independent accumulators per 64-byte
   block avoid serial dependency stalls so hashing runs near memory speed.
   On ARM64 hardware CRC32C replaces scalar FNV-1a while keeping every byte
   and the trailing length folded into a non-zero 64-bit digest. */
uint64_t hv_pvg_hash_bytes(const uint8_t *from, uint64_t len) {
#if defined(__ARM_FEATURE_CRC32)
    uint32_t c[8] = {
        0xcbf29ce4u ^ (uint32_t)len,
        0x9e3779b9u ^ (uint32_t)(len >> 32),
        0x165667b1u, 0x27d4eb2fu,
        0x85ebca77u, 0x9ae16a3bu,
        0x2545f491u, 0x4f6cdd1du,
    };
    uint64_t i = 0;
    for (; i + 64 <= len; i += 64) {
        uint64_t v[8];
        memcpy(v, from + i, sizeof v);
        for (int k = 0; k < 8; k++) c[k] = __crc32cd(c[k], v[k]);
    }
    for (; i + 8 <= len; i += 8) {
        uint64_t v;
        memcpy(&v, from + i, sizeof v);
        c[0] = __crc32cd(c[0], v);
    }
    for (; i < len; i++) c[0] = __crc32cb(c[0], from[i]);

    uint64_t h0 = (((uint64_t)c[0] << 32) | c[1]) ^ len;
    uint64_t h1 = ((uint64_t)c[2] << 32) | c[3];
    uint64_t h2 = ((uint64_t)c[4] << 32) | c[5];
    uint64_t h3 = ((uint64_t)c[6] << 32) | c[7];
    uint64_t h = mix64(h0 ^ 0x9e3779b97f4a7c15ull) ^ mix64(h1 ^ 0xc2b2ae3d27d4eb4full) ^
                 mix64(h2 ^ 0x165667b19e3779f9ull) ^ mix64(h3 ^ 0x85ebca77c2b2ae63ull);
    return h ? h : 1;
#else
    uint64_t h[8] = {0xcbf29ce484222325ull ^ len, 0x9e3779b97f4a7c15ull, 0xc2b2ae3d27d4eb4full, 0x165667b19e3779f9ull,
                     0x27d4eb2f165667c5ull, 0x85ebca77c2b2ae63ull, 0x9ae16a3b2f90404full, 0x2545f4914f6cdd1dull};
    uint64_t i = 0;
    for (; i + 64 <= len; i += 64) {
        uint64_t v[8];
        memcpy(v, from + i, sizeof v);
        for (int k = 0; k < 8; k++) h[k] = (h[k] ^ v[k]) * 0x100000001b3ull;
    }
    for (; i + 8 <= len; i += 8) {
        uint64_t v;
        memcpy(&v, from + i, sizeof v);
        h[0] = (h[0] ^ v) * 0x100000001b3ull;
    }
    if (i < len) { /* the last few bytes, zero-padded; len is folded in above so a shorter tail cannot match a longer one */
        uint64_t v = 0;
        memcpy(&v, from + i, (size_t)(len - i));
        h[0] = (h[0] ^ v) * 0x100000001b3ull;
    }
    uint64_t hash = 0;
    for (int k = 0; k < 8; k++) hash ^= (h[k] ^ (uint64_t)k) * 0xff51afd7ed558ccdull;
    return hash ^ (hash >> 31);
#endif
}
