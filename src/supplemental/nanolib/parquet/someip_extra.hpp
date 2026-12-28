// SPDX-License-Identifier: MIT
#pragma once

#include "someip_archive.hpp"

namespace someip_archive {
constexpr const char *extra_key = "nmq.someip.extra";
constexpr const char *sparse_tag = "sparse-v1-k150";

// Each row starts with a format byte. Mode 0 stores seven bytes per message.
// Mode 1 shares Client ID, Protocol/Interface Version and Return Code across
// the row. Only deltas other than +1 are present, each preceded by the number
// of intervening +1 messages. The 128 KiB batch limit bounds gaps to 8190.
class ExtraReader {
    const uint8_t *bytes;
    size_t size;
    size_t pos;
    size_t exception = SIZE_MAX;
    bool shared;

    void advance(size_t from) {
        if (pos == size) {
            exception = SIZE_MAX;
            return;
        }
        size_t gap = bytes[pos++];
        if (gap >= 128) {
            check(pos < size && bytes[pos] > 0 && bytes[pos] < 128);
            gap = (gap & 127) | (size_t(bytes[pos++]) << 7);
        }
        check(size - pos >= 2);
        exception = from + gap;
    }

  public:
    ExtraReader(const uint8_t *x, size_t len) : bytes(x), size(len) {
        check(x && len && len <= 1 + 7 * ((limit - 16) / 16) && x[0] <= 1);
        shared = x[0] == 1;
        pos = shared ? 6 : 1;
        if (shared) {
            check(size >= pos);
            advance(0);
        }
    }

    // Restore the non-session fields and return the Session ID delta.
    uint16_t read(uint8_t *msg, size_t index) {
        if (shared) {
            msg[8] = bytes[1];
            msg[9] = bytes[2];
            msg[12] = bytes[3];
            msg[13] = bytes[4];
            msg[15] = bytes[5];
            if (index != exception)
                return 1;
            const uint16_t delta = uint16_t(bytes[pos]) << 8 | bytes[pos + 1];
            check(delta != 1);
            pos += 2;
            advance(index + 1);
            return delta;
        }
        check(size - pos >= 7);
        const auto *p = bytes + pos;
        pos += 7;
        msg[8] = p[0];
        msg[9] = p[1];
        msg[12] = p[4];
        msg[13] = p[5];
        msg[15] = p[6];
        return uint16_t(p[2]) << 8 | p[3];
    }

    void finish() const { check(pos == size && exception == SIZE_MAX); }
};

// One instance per file and direction. Compact and extra can be written in
// separate column passes. Only extra and restore advance the predictor.
class SplitCodec {
    SessionDeltas sessions;
    Bytes data, plain, sparse, full;

  public:
    const Bytes &compact(const uint8_t *row, size_t n) {
        check(valid(row, n));
        data.resize(n);
        std::memcpy(data.data(), row, 16);
        size_t out = 16;
        for (size_t i = 16; i < n;) {
            const auto *msg = row + i;
            const auto length = get(msg + 4);
            auto *record = data.data() + out;
            put(record, length - 3); // Message ID, Message Type and complete payload
            put(record + 4, get(msg));
            record[8] = msg[14];
            std::memcpy(record + 9, msg + 16, length - 8);
            i += 8 + length;
            out += 1 + length;
        }
        put(data.data() + 12, out - 16);
        data.resize(out);
        return data;
    }

    const Bytes &extra(const uint8_t *row, size_t n, int64_t index) {
        sessions.begin(index);
        check(valid(row, n));
        const auto *first = row + 16;
        plain.assign(1, 0);
        sparse.assign({1, first[8], first[9], first[12], first[13], first[15]});
        bool shared = true;
        size_t gap = 0;
        for (size_t i = 16; i < n;) {
            const auto *msg = row + i;
            const uint16_t sid = uint16_t(msg[10]) << 8 | msg[11];
            const uint16_t delta = sessions.apply<true>(get(msg), sid);
            plain.insert(plain.end(), {msg[8], msg[9], uint8_t(delta >> 8), uint8_t(delta),
                                       msg[12], msg[13], msg[15]});
            shared = shared && msg[8] == first[8] && msg[9] == first[9] &&
                     msg[12] == first[12] && msg[13] == first[13] && msg[15] == first[15];
            if (shared) {
                if (delta == 1) {
                    ++gap;
                } else {
                    if (gap >= 128) {
                        sparse.push_back(uint8_t(128 | (gap & 127)));
                        gap >>= 7;
                    }
                    sparse.push_back(uint8_t(gap));
                    sparse.push_back(uint8_t(delta >> 8));
                    sparse.push_back(uint8_t(delta));
                    gap = 0;
                }
            }
            i += 8 + get(msg + 4);
        }
        sessions.finish(index);
        return shared && sparse.size() < plain.size() ? sparse : plain;
    }

    const Bytes &restore(const uint8_t *compact, size_t n, const uint8_t *x,
                         size_t len, int64_t index) {
        sessions.begin(index);
        check(envelope(compact, n));
        ExtraReader fields(x, len);
        full.assign(compact, compact + 16);
        size_t count = 0;
        for (size_t i = 16; i < n;) {
            const auto *record = compact + i;
            check(n - i >= 9);
            const auto k = get(record);
            check(k >= 5 && k <= n - i - 4 && k + 11 <= limit - full.size());
            const auto out = full.size();
            full.resize(out + 11 + k);
            auto *msg = full.data() + out;
            const auto id = get(record + 4);
            put(msg, id);
            put(msg + 4, k + 3);
            const auto delta = fields.read(msg, count++);
            const auto sid = sessions.apply<false>(id, delta);
            msg[10] = sid >> 8;
            msg[11] = sid;
            msg[14] = record[8];
            check(msg[12] == 1 && !(msg[14] & 0x20));
            std::memcpy(msg + 16, record + 9, k - 5);
            i += 4 + k;
        }
        fields.finish();
        put(full.data() + 12, full.size() - 16);
        sessions.finish(index);
        return full;
    }
};
} // namespace someip_archive
