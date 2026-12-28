// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace someip_archive {
using Bytes = std::vector<uint8_t>;
constexpr const char *key = "nmq.someip.archive";
constexpr const char *version = "delta-ref-v1-k150-t16";
constexpr uint32_t reference = 0x80000000u;
constexpr size_t limit = 128 * 1024;
constexpr unsigned interval = 150;
constexpr size_t max_keys = 4096;
constexpr size_t cache_limit = 4 * 1024 * 1024;

inline uint32_t get(const uint8_t *p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
inline void put(uint8_t *p, uint32_t u) {
    p[0] = u >> 24;
    p[1] = u >> 16;
    p[2] = u >> 8;
    p[3] = u;
}
inline void check(bool ok) {
    if (!ok)
        throw std::runtime_error("invalid SOME/IP archive");
}
inline bool envelope(const uint8_t *p, size_t n) {
    return p && n > 16 && n <= limit && get(p + 8) == 0 && get(p + 12) == n - 16;
}
// Validate before opening the writer. An incompatible file is stored raw,
// including the offending row, without tagging any of its rows as encoded.
inline bool valid(const uint8_t *p, size_t n) {
    if (!envelope(p, n))
        return false;
    for (size_t i = 16; i < n;) {
        if (n - i < 16 || p[i + 12] != 1 || (p[i + 14] & 0x20))
            return false;
        auto len = get(p + i + 4);
        if (len < 8 || len > n - i - 8)
            return false;
        i += 8 + len;
    }
    return true;
}

// The two on-disk versions use the same predictor per Message ID. Its
// admission order, key limit and modulo-65536 arithmetic are part of v1.
class SessionDeltas {
    std::unordered_map<uint32_t, uint16_t> sessions;
    int64_t next = -1;

  public:
    void begin(int64_t index) {
        check(index >= 0 && index < INT64_MAX);
        if (index % interval == 0)
            sessions.clear();
        else
            check(index == next);
        // A partial row must not seed a following delta after a decode error.
        next = -1;
    }
    void finish(int64_t index) { next = index + 1; }
    template <bool encode> uint16_t apply(uint32_t id, uint16_t value) {
        auto it = sessions.find(id);
        const uint16_t prev = it == sessions.end() ? 0 : it->second;
        const uint16_t result = encode ? uint16_t(value - prev) : uint16_t(value + prev);
        const uint16_t current = encode ? value : result;
        if (it != sessions.end())
            it->second = current;
        else if (sessions.size() < max_keys)
            sessions.emplace(id, current);
        return result;
    }
};

// Legacy two-column archives may refer to previously stored payloads.
class Codec {
    SessionDeltas sessions;
    std::unordered_map<uint64_t, Bytes> payloads;
    size_t cached = 0;
    Bytes scratch;

  public:
    template <bool encode> const Bytes &convert(const uint8_t *row, size_t n, int64_t index) {
        sessions.begin(index);
        check(envelope(row, n));
        if (index % interval == 0) {
            payloads.clear();
            cached = 0;
        }
        scratch.assign(row, row + 16);
        for (size_t i = 16; i < n;) {
            const auto *p = row + i;
            check(n - i >= 16 && p[12] == 1 && !(p[14] & 0x20));
            auto len = get(p + 4);
            const bool flagged = (len & reference) != 0;
            len &= ~reference;
            check(len >= 8 && len <= limit - 24 && (!flagged || (!encode && len >= 24)));
            size_t size = len - 8, step = 16 + (flagged ? 0 : size);
            check(step <= n - i);
            uint32_t id = get(p);
            uint16_t cur = uint16_t(p[10]) << 8 | p[11];
            uint16_t sid = sessions.apply<encode>(id, cur);

            const uint8_t *body = p + 16;
            bool reuse = flagged;
            if (size >= 16) {
                uint64_t k = (uint64_t(id) << 32) | (uint32_t(p[8]) << 24) | (p[9] << 16) |
                             (p[13] << 8) | p[14];
                auto old = payloads.find(k);
                bool same_size = old != payloads.end() && old->second.size() == size;
                if (encode)
                    reuse = same_size && memcmp(old->second.data(), body, size) == 0;
                if (reuse) {
                    check(same_size);
                    body = old->second.data();
                } else {
                    if (old != payloads.end()) {
                        cached -= old->second.size();
                        payloads.erase(old);
                    }
                    if (payloads.size() < max_keys && size <= cache_limit - cached) {
                        payloads.emplace(k, Bytes(body, body + size));
                        cached += size;
                    }
                }
            }
            const size_t dst = scratch.size();
            bool omit = encode && reuse;
            check(dst + 16 + (omit ? 0 : size) <= limit);
            scratch.insert(scratch.end(), p, p + 16);
            put(scratch.data() + dst + 4, omit ? (len | reference) : len);
            scratch[dst + 10] = sid >> 8;
            scratch[dst + 11] = sid;
            if (!omit)
                scratch.insert(scratch.end(), body, body + size);
            i += step;
        }
        put(scratch.data() + 12, scratch.size() - 16);
        sessions.finish(index);
        return scratch;
    }
};
} // namespace someip_archive
