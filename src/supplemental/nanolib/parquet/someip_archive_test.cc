// SPDX-License-Identifier: MIT
#include "someip_extra.hpp"
#include <nuts.h>
using namespace someip_archive;

static Bytes make_row(uint32_t id, uint16_t sid, size_t payload, uint8_t value = 0x55) {
    Bytes row(32);
    row.resize(32 + payload, value);
    put(row.data() + 12, 16 + payload);
    put(row.data() + 16, id);
    put(row.data() + 20, 8 + payload);
    row[26] = sid >> 8;
    row[27] = sid;
    row[28] = 1;
    return row;
}

static void round_trip() {
    Codec writer, reader;
    for (int i = 0; i < 310; ++i) {
        auto row = make_row(42, uint16_t(i - 1), 16);
        auto original = row;
        auto encoded = writer.convert<true>(row.data(), row.size(), i);
        NUTS_TRUE(original == row);
        NUTS_TRUE(encoded.size() == (i % interval == 0 ? 48u : 32u));
        NUTS_TRUE(((get(encoded.data() + 20) & reference) != 0) == (i % interval != 0));
        if (i % interval)
            NUTS_TRUE(encoded[26] == 0 && encoded[27] == 1);
        NUTS_TRUE(reader.convert<false>(encoded.data(), encoded.size(), i) == original);
    }
}

static void isolation() {
    for (unsigned offset : {16u, 24u, 25u, 29u, 30u, 32u}) {
        Codec writer, reader;
        for (int i = 0; i < 2; ++i) {
            auto row = make_row(1, i, 16);
            row[offset] ^= i;
            const auto &encoded = writer.convert<true>(row.data(), row.size(), i);
            NUTS_TRUE(encoded.size() == row.size());
            NUTS_TRUE(reader.convert<false>(encoded.data(), encoded.size(), i) == row);
        }
    }
    for (size_t n : {0, 15, 16, 1000}) {
        Codec writer;
        auto row = make_row(1, 2, n);
        writer.convert<true>(row.data(), row.size(), 0);
        const auto &encoded = writer.convert<true>(row.data(), row.size(), 1);
        NUTS_TRUE(encoded.size() == (n < 16 ? row.size() : 32));
    }
}

static void malformed() {
    auto row = make_row(7, 42, 16);
    NUTS_TRUE(valid(row.data(), row.size()));
    for (size_t n = 0; n < row.size(); ++n)
        NUTS_TRUE(!valid(row.data(), n));
    row[30] = 0x20;
    NUTS_TRUE(!valid(row.data(), row.size()));
    row[30] = 0;
    row.resize(32);
    put(row.data() + 12, 16);
    put(row.data() + 20, 24 | reference);
    NUTS_TRUE(!valid(row.data(), row.size()));
    for (int i : {0, 1, 150}) {
        bool rejected = false;
        try {
            Codec().convert<false>(row.data(), row.size(), i);
        } catch (const std::runtime_error &) {
            rejected = true;
        }
        NUTS_TRUE(rejected);
    }
}

static void bounded_cache() {
    for (size_t size : {size_t(16), size_t(65000)}) {
        Codec writer, reader;
        // Multiple messages per batch fill the key or byte limit before reset.
        for (int i = 0; i < 100; ++i) {
            auto row = make_row(0, i, size);
            for (int j = 0; j < (size == 16 ? 64 : 1); ++j) {
                auto item = make_row(1 + i * 64 + j, i, size);
                row.insert(row.end(), item.begin() + 16, item.end());
            }
            put(row.data() + 12, row.size() - 16);
            const auto &encoded = writer.convert<true>(row.data(), row.size(), i);
            NUTS_TRUE(reader.convert<false>(encoded.data(), encoded.size(), i) == row);
        }
    }
}
static void append(Bytes &row, const Bytes &msg) {
    row.insert(row.end(), msg.begin() + 16, msg.end());
    put(row.data() + 12, row.size() - 16);
}

template <class F> static void expect_bad(F fn) {
    bool rejected = false;
    try {
        fn();
    } catch (const std::runtime_error &) {
        rejected = true;
    }
    NUTS_TRUE(rejected);
}

static void split_wire() {
    // Byte-for-byte compatibility with the compact consumer and sparse-v1-k150.
    Bytes row = {1,2,3,4,5,6,7,8, 0,0,0,0, 0,0,0,18,
                 0x12,0x34,0x56,0x78, 0,0,0,10, 0x81,0x77,0x43,0x21,
                 1,0x15,0x80,9, 0xaa,0xbb};
    const Bytes compact = {1,2,3,4,5,6,7,8, 0,0,0,0, 0,0,0,11,
                           0,0,0,7, 0x12,0x34,0x56,0x78, 0x80,0xaa,0xbb};
    const Bytes plain = {0,0x81,0x77,0x43,0x21,1,0x15,9};
    const Bytes shared = {1,0x81,0x77,1,0x15,9};
    SplitCodec writer, reader;
    for (int i = 0; i < 2; ++i) {
        const auto &data = writer.compact(row.data(), row.size());
        const auto &x = writer.extra(row.data(), row.size(), i);
        NUTS_TRUE(data == compact);
        NUTS_TRUE(x == (i ? shared : plain));
        NUTS_TRUE(reader.restore(data.data(), data.size(), x.data(), x.size(), i) == row);
        row[27]++;
    }
}

static void split_mixed() {
    // The predictor is per Message ID, including repeats within one row.
    auto row = make_row(1, 65535, 0);
    append(row, make_row(2, 1, 0));
    append(row, make_row(1, 0, 0));
    append(row, make_row(1, 0, 0));
    append(row, make_row(2, 5, 0));
    const Bytes sparse = {1,0,0,1,0,0, 0,0xff,0xff, 2,0,0, 0,0,4};
    SplitCodec writer, reader;
    for (unsigned offset : {14u, 8u, 9u, 13u, 15u}) {
        auto mixed = row;
        mixed[32 + offset] = 2;
        const auto &data = writer.compact(mixed.data(), mixed.size());
        const auto &x = writer.extra(mixed.data(), mixed.size(), 0);
        // Only Message Type lives in the compact record.
        if (offset == 14)
            NUTS_TRUE(x == sparse);
        else
            NUTS_TRUE(x[0] == 0 && x.size() == 1 + 5 * 7);
        NUTS_TRUE(reader.restore(data.data(), data.size(), x.data(), x.size(), 0) == mixed);
    }
}

static void split_limits() {
    SplitCodec writer, reader;
    Bytes row(16);
    for (size_t i = 0; i <= max_keys; ++i)
        append(row, make_row(i, 1, 0));
    const Bytes no_gaps = {1,0,0,1,0,0};
    for (int i = 0; i <= 1; ++i) {
        const auto &data = writer.compact(row.data(), row.size());
        const auto &x = writer.extra(row.data(), row.size(), i);
        // Once full, the last ID always uses a zero predictor.
        const Bytes untracked = {1,0,0,1,0,0, 2,0,2, 0,0,2};
        NUTS_TRUE(x == (i ? untracked : no_gaps));
        NUTS_TRUE(reader.restore(data.data(), data.size(), x.data(), x.size(), i) == row);
        row = make_row(0, 2, 0);
        for (auto id : {max_keys - 1, max_keys, max_keys})
            append(row, make_row(id, 2, 0));
    }
    row = make_row(0xffffffff, 1, limit - 32);
    auto data = writer.compact(row.data(), row.size());
    auto x = writer.extra(row.data(), row.size(), 0);
    NUTS_TRUE(reader.restore(data.data(), data.size(), x.data(), x.size(), 0) == row);

    row.resize(16);
    for (unsigned i = 1; i <= 8191; ++i)
        append(row, make_row(0, i == 8191 ? i + 4 : i, 0));
    data = writer.compact(row.data(), row.size());
    x = writer.extra(row.data(), row.size(), 0);
    const Bytes max_gap = {1,0,0,1,0,0, 0xfe,0x3f,0,5};
    NUTS_TRUE(x == max_gap);
    NUTS_TRUE(reader.restore(data.data(), data.size(), x.data(), x.size(), 0) == row);
    // A compact row can fit below 128 KiB while its restored row would overflow.
    data.insert(data.end(), {0,0,0,5,0,0,0,0,0});
    put(data.data() + 12, data.size() - 16);
    expect_bad([&] { reader.restore(data.data(), data.size(), x.data(), x.size(), 0); });
}

static void split_restarts() {
    SplitCodec writer, reader;
    for (int i = 0; i < 310; ++i) {
        auto row = make_row(0, uint16_t(i - 1), 32);
        auto data = writer.compact(row.data(), row.size());
        auto x = writer.extra(row.data(), row.size(), i);
        NUTS_TRUE(data.size() == 16 + 9 + 32);
        NUTS_TRUE(x[0] == (i % interval == 0 ? 0 : 1));
        NUTS_TRUE(reader.restore(data.data(), data.size(), x.data(), x.size(), i) == row);
        if (i % interval == 0)
            NUTS_TRUE(SplitCodec().restore(data.data(), data.size(), x.data(), x.size(), i) == row);
    }
}

static void split_malformed() {
    SplitCodec writer, reader;
    auto row = make_row(5, 1, 0);
    auto data = writer.compact(row.data(), row.size());
    auto x = writer.extra(row.data(), row.size(), 0);
    auto reject = [&](const Bytes &d, const Bytes &e, int64_t index = 0) {
        expect_bad([&] { reader.restore(d.data(), d.size(), e.data(), e.size(), index); });
    };
    reject(data, {});
    reject(data, {2});
    reject(data, {0,0,0,0,1,0,0,0});             // invalid protocol
    reject(data, {0,0,0,0,1,1,0});               // short literal
    reject(data, {1,0,0,1,0});                   // short common fields
    reject(data, {1,0,0,1,0,0, 0,0});            // short exception
    reject(data, {1,0,0,1,0,0, 1,0,2});          // exception past last message
    reject(data, {1,0,0,1,0,0, 0,0,1});          // redundant exception
    reject(data, {1,0,0,1,0,0, 128,0,0,2});      // overlong gap
    reject(data, {1,0,0,1,0,0, 128,128,1,0,2});  // gap overflow
    reject(data, x, -1);
    reject(data, x, INT64_MAX);
    reject(data, x, 1);
    auto bad = data;
    put(bad.data() + 16, UINT32_MAX);
    reject(bad, x);
    bad = data;
    bad.back() = 0x20;
    reject(bad, x);
    row[28] = 0;
    expect_bad([&] { writer.compact(row.data(), row.size()); });
    expect_bad([&] { writer.extra(row.data(), row.size(), 1); });
    // An error after predictor mutation requires restarting at a recovery row.
    reader.restore(data.data(), data.size(), x.data(), x.size(), 0);
    reject(bad, x, 1);
    reject(data, x, 2);
    reject(data, x, 1);
    reader.restore(data.data(), data.size(), x.data(), x.size(), interval);
}

NUTS_TESTS = {
    {"Archive wrap, reference and restart", round_trip},
    {"Archive keys and threshold", isolation},
    {"Archive malformed input", malformed},
    {"Archive predictor limits", bounded_cache},
    {"Split compact and sparse bytes", split_wire},
    {"Split exceptions and mixed headers", split_mixed},
    {"Split predictor and row bounds", split_limits},
    {"Split checkpoint and repeated payload", split_restarts},
    {"Split rejects malformed data and predictor discontinuities", split_malformed},
    {nullptr, nullptr},
};
