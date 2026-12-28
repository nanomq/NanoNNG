// SPDX-License-Identifier: MIT
#pragma once

#include "nng/supplemental/nanolib/parquet.h"
#include "someip_extra.hpp"
#include <arrow/util/key_value_metadata.h>
#include <cstdlib>
#include <memory>
#include <parquet/api/reader.h>

namespace someip_archive {
// Only a versioned footer enables reconstruction. The old delta/reference
// files use two columns, the split archive uses three. Never guess by topic.
enum class Layout { raw, legacy, split };

inline Layout layout(const parquet::FileMetaData &meta) {
    const auto kv = meta.key_value_metadata();
    if (!kv)
        return Layout::raw;
    Layout found = Layout::raw;
    for (int i = 0; i < kv->size(); ++i) {
        if (kv->key(i) == key) {
            check(found == Layout::raw && kv->value(i) == version);
            found = Layout::legacy;
        } else if (kv->key(i) == extra_key) {
            check(found == Layout::raw && kv->value(i) == sparse_tag);
            found = Layout::split;
        }
    }
    if (found == Layout::raw)
        return found;

    const int count = found == Layout::split ? 3 : 2;
    check(meta.num_row_groups() == 1 && meta.num_columns() == count &&
          meta.schema()->group_node()->field_count() == count &&
          meta.num_rows() > 0 && meta.RowGroup(0)->num_rows() == meta.num_rows());
    const char *names[] = {"ts", "data", "extra"};
    for (int i = 0; i < count; ++i) {
        const auto *column = meta.schema()->Column(i);
        check(column->name() == names[i] && !column->max_repetition_level() &&
              column->max_definition_level() == (i ? 1 : 0) &&
              column->physical_type() == (i ? parquet::Type::BYTE_ARRAY : parquet::Type::INT64));
    }
    return found;
}
inline bool marked(const parquet::FileMetaData &meta) {
    return layout(meta) != Layout::raw;
}

template <class T> auto allocate(size_t count = 1) {
    auto *p = static_cast<T *>(std::calloc(count, sizeof(T)));
    if (!p)
        throw std::bad_alloc();
    return std::unique_ptr<T, decltype(&std::free)>(p, &std::free);
}
struct DeletePacket {
    void operator()(parquet_data_packet *p) const {
        std::free(p->data);
        std::free(p);
    }
};
using Packet = std::unique_ptr<parquet_data_packet, DeletePacket>;
inline Packet copy_packet(const uint8_t *bytes, size_t size) {
    Packet p(allocate<parquet_data_packet>().release());
    p->size = size;
    p->data = allocate<uint8_t>(size ? size : 1).release();
    if (size)
        std::memcpy(p->data, bytes, size);
    return p;
}

inline Packet copy_packet(const Bytes &bytes) {
    return copy_packet(bytes.data(), bytes.size());
}

// Scan timestamps in physical order. Decode only segments containing matches,
// always beginning at a reset, even for an exact-key or sparse request.
template <class Select> void scan(parquet::ParquetFileReader &file, Select select) {
    const auto format = layout(*file.metadata());
    check(format != Layout::raw);
    auto group = file.RowGroup(0);
    auto times = std::static_pointer_cast<parquet::Int64Reader>(group->Column(0));
    auto rows = std::static_pointer_cast<parquet::ByteArrayReader>(group->Column(1));
    std::shared_ptr<parquet::ByteArrayReader> extras;
    if (format == Layout::split)
        extras = std::static_pointer_cast<parquet::ByteArrayReader>(group->Column(2));
    Codec legacy;
    SplitCodec split;
    int64_t pos = 0;
    const auto count = file.metadata()->num_rows();
    for (int64_t i = 0; i < count; ++i) {
        int64_t ts, n;
        check(times->ReadBatch(1, nullptr, nullptr, &ts, &n) == 1 && n == 1);
        select(static_cast<uint64_t>(ts), [&]() -> const Bytes & {
            const auto start = i - i % interval;
            if (pos < start) {
                check(rows->Skip(start - pos) == start - pos);
                if (extras)
                    check(extras->Skip(start - pos) == start - pos);
                pos = start;
            }
            while (pos <= i) {
                parquet::ByteArray value;
                int16_t level;
                check(rows->ReadBatch(1, &level, nullptr, &value, &n) == 1 && n == 1);
                parquet::ByteArray extra;
                if (extras)
                    check(extras->ReadBatch(1, &level, nullptr, &extra, &n) == 1 && n == 1);
                const auto &result = extras
                    ? split.restore(value.ptr, value.len, extra.ptr, extra.len, pos)
                    : legacy.convert<false>(value.ptr, value.len, pos);
                if (pos++ == i)
                    return result;
            }
            throw std::logic_error("repeated physical row");
        });
    }
}

inline std::vector<parquet_data_packet *> points(parquet::ParquetFileReader &file,
                                                 const std::vector<uint64_t> &keys) {
    std::unordered_map<uint64_t, std::vector<size_t>> wanted;
    std::vector<Packet> packets(keys.size());
    for (size_t i = 0; i < keys.size(); ++i)
        wanted[keys[i]].push_back(i);
    scan(file, [&](uint64_t ts, auto read) {
        auto it = wanted.find(ts);
        if (it == wanted.end())
            return;
        const auto &value = read();
        for (auto index : it->second)
            packets[index] = copy_packet(value);
        wanted.erase(it);
    });
    std::vector<parquet_data_packet *> result(keys.size());
    for (size_t i = 0; i < keys.size(); ++i)
        result[i] = packets[i].release();
    return result;
}

inline parquet_data_ret *span(parquet::ParquetFileReader &file, const uint64_t *keys,
                              const char **schema, uint16_t cols) {
    check(keys && keys[0] <= keys[1]);
    bool selected = !cols;
    for (size_t i = 0; i < cols; ++i)
        if (schema && schema[i] && std::strcmp(schema[i], "data") == 0)
            selected = true;
    if (!selected)
        return nullptr;
    std::vector<uint64_t> times;
    std::vector<Packet> packets;
    scan(file, [&](uint64_t ts, auto read) {
        if (ts < keys[0] || ts > keys[1])
            return;
        times.push_back(ts);
        packets.push_back(copy_packet(read()));
    });
    if (times.empty())
        return nullptr;
    check(times.size() <= UINT32_MAX);
    auto result = allocate<parquet_data_ret>();
    auto ts = allocate<uint64_t>(times.size());
    auto data = allocate<parquet_data_packet *>(times.size());
    auto columns = allocate<parquet_data_packet **>();
    auto names = allocate<char *>();
    auto name = allocate<char>(sizeof("data"));
    std::memcpy(name.get(), "data", sizeof("data"));
    for (size_t i = 0; i < times.size(); ++i) {
        ts.get()[i] = times[i];
        data.get()[i] = packets[i].release();
    }
    *columns = data.release();
    *names = name.release();
    result->schema = names.release();
    result->col_len = 1;
    result->row_len = times.size();
    result->ts = ts.release();
    result->payload_arr = columns.release();
    return result.release();
}
} // namespace someip_archive
