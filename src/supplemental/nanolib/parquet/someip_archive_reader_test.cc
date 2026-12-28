// SPDX-License-Identifier: MIT
#include "someip_archive_reader.hpp"
#include <arrow/io/memory.h>
#include <parquet/api/writer.h>
#include <nuts.h>
#include "parquet_file_manager.h"
#include <atomic>
#include <fstream>
#include <unistd.h>

extern parquet_file_manager file_manager;
extern std::atomic_bool is_available;

namespace {
using namespace someip_archive;
constexpr int count = 153;
constexpr int64_t base = 1000;

// Independent wire fixtures lock the archived bytes across writer changes.
// Row 149 has no payload. All other rows reuse the same 16 bytes.
Bytes full(int i) {
    Bytes b(32);
    if (i != 149)
        b.resize(48, 0x5a);
    put(b.data() + 4, 2000 + i / 2); // batch timestamp differs from storage key
    put(b.data() + 12, b.size() - 16);
    put(b.data() + 16, 0x12345678);
    put(b.data() + 20, b.size() - 24);
    put(b.data() + 24, 0x43210000u | uint16_t(65535 + i));
    put(b.data() + 28, 0x01020200);
    return b;
}

Bytes cell(Layout layout, int column, int i) {
    Bytes b = full(i);
    if (layout == Layout::raw)
        return b;
    if (layout == Layout::legacy) {
        if (i % 150 != 0) {
            b[26] = 0;
            b[27] = 1;
            if (i != 149) {
                b.resize(32);
                put(b.data() + 12, 16);
                put(b.data() + 20, 0x80000018u); // previous payload
            }
        }
        return b;
    }
    if (column == 2) {
        if (i % 150 == 0)
            return {0, 0x43, 0x21, b[26], b[27], 1, 2, 0};
        return {1, 0x43, 0x21, 1, 2, 0}; // shared header, implicit Session ID +1
    }
    // Compact length, Message ID and Message Type precede the original payload.
    b.erase(b.begin() + 25, b.begin() + 32);
    put(b.data() + 12, b.size() - 16);
    put(b.data() + 16, b.size() - 20);
    put(b.data() + 20, 0x12345678);
    b[24] = 2;
    return b;
}

std::unique_ptr<parquet::ParquetFileReader>
fixture(Layout layout, int corrupt = -1,
        std::shared_ptr<::arrow::KeyValueMetadata> metadata = nullptr,
        const char *path = nullptr) {
    using namespace parquet;
    using schema::PrimitiveNode;
    schema::NodeVector fields{
        PrimitiveNode::Make("ts", Repetition::REQUIRED, Type::INT64),
        PrimitiveNode::Make("data", Repetition::OPTIONAL, Type::BYTE_ARRAY)};
    if (layout == Layout::split)
        fields.push_back(PrimitiveNode::Make("extra", Repetition::OPTIONAL, Type::BYTE_ARRAY));
    if (!metadata) {
        metadata = ::arrow::key_value_metadata({"nmq.created_by"}, {"NanoMQ"});
        if (layout == Layout::split)
            metadata->Append("nmq.someip.extra", "sparse-v1-k150");
        else if (layout == Layout::legacy)
            metadata->Append("nmq.someip.archive", "delta-ref-v1-k150-t16");
    }
    auto schema_node = std::static_pointer_cast<schema::GroupNode>(
        schema::GroupNode::Make("schema", Repetition::REQUIRED, fields));
    auto sink = ::arrow::io::BufferOutputStream::Create().ValueOrDie();
    auto props = WriterProperties::Builder().disable_dictionary()->data_pagesize(128)->build();
    auto writer = ParquetFileWriter::Open(sink, schema_node, props, metadata);
    auto group = writer->AppendRowGroup();
    auto times = static_cast<Int64Writer *>(group->NextColumn());
    for (int i = 0; i < count; ++i) {
        int64_t ts = base + i;
        times->WriteBatch(1, nullptr, nullptr, &ts);
    }
    for (size_t c = 1; c < fields.size(); ++c) {
        auto column = static_cast<ByteArrayWriter *>(group->NextColumn());
        for (int i = 0; i < count; ++i) {
            auto bytes = cell(layout, c, i);
            if (c == 2 && i == corrupt)
                bytes.resize(1); // truncated shared header
            ByteArray value(static_cast<uint32_t>(bytes.size()), bytes.data());
            int16_t level = 1;
            column->WriteBatch(1, &level, nullptr, &value);
        }
    }
    group->Close();
    writer->Close();
    auto buffer = sink->Finish().ValueOrDie();
    if (path) {
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char *>(buffer->data()), buffer->size());
        NUTS_ASSERT(out.good());
    }
    return ParquetFileReader::Open(std::make_shared<::arrow::io::BufferReader>(buffer));
}

bool matches(const parquet_data_packet *p, int i) {
    const auto expected = full(i);
    return p && p->size == expected.size() && std::memcmp(p->data, expected.data(), p->size) == 0;
}

void queries() {
    for (auto layout : {Layout::split, Layout::legacy}) {
        auto file = fixture(layout);
        NUTS_ASSERT(marked(*file->metadata()));
        Packet single(points(*file, {base + 152}).at(0));
        NUTS_TRUE(matches(single.get(), 152));

        // Sparse, unsorted keys, a duplicate and a miss.
        auto packets = points(*file, {base + 151, 0, base + 2, base + 151});
        NUTS_ASSERT(packets.size() == 4);
        NUTS_TRUE(matches(packets[0], 151) && matches(packets[2], 2));
        NUTS_TRUE(!packets[1] && matches(packets[3], 151));
        NUTS_TRUE(packets[0] != packets[3]);
        for (auto *p : packets)
            Packet{p};

        uint64_t keys[] = {base + 148, base + 151};
        const char *projection[] = {"ts", "data"};
        const char *internal[] = {"extra"};
        NUTS_TRUE(!span(*file, keys, internal, 1));
        auto *r = span(*file, keys, projection, 2);
        NUTS_ASSERT(r && r->col_len == 1 && r->row_len == 4);
        NUTS_TRUE(std::strcmp(r->schema[0], "data") == 0);
        for (unsigned i = 0; i < r->row_len; ++i) {
            Packet p(r->payload_arr[0][i]);
            NUTS_TRUE(r->ts[i] == keys[0] + i && matches(p.get(), 148 + i));
        }
        std::free(r->payload_arr[0]);
        std::free(r->payload_arr);
        std::free(r->schema[0]);
        std::free(r->schema);
        std::free(r->ts);
        std::free(r);
    }
}

// Exercise the public C entry point. File grouping must not change the
// caller's order or shift results left when a timestamp is absent.
void cross_file_queries() {
    char dir[] = "/tmp/nng-archive-XXXXXX";
    NUTS_ASSERT(mkdtemp(dir) != nullptr);
    char topic[] = "test_archive";
    conf_parquet conf{};
    conf.enable = true;
    conf.dir = dir;
    conf.file_size = UINT64_MAX;
    conf.file_count = 8;
    conf_exchange_node node{};
    node.topic = topic;
    node.parquet = &conf;
    auto previous_manager = std::move(file_manager);
    file_manager.add_queue(&node);
    std::string a = std::string(dir) + "/a", b = std::string(dir) + "/b";
    std::string raw = std::string(dir) + "/raw";
    fixture(Layout::raw, -1, nullptr, raw.c_str());
    file_manager.update_queue(topic, strdup(raw.c_str()));
    fixture(Layout::split, -1, nullptr, a.c_str());
    fixture(Layout::legacy, -1, nullptr, b.c_str());
    file_manager.update_queue(topic, strdup(a.c_str()));
    file_manager.update_queue(topic, strdup(b.c_str()));
    bool previous = is_available.exchange(true);
    Packet single(parquet_find_data_packet(nullptr, a.data(), base + 152));
    NUTS_TRUE(matches(single.get(), 152));
    char *files[] = {a.data(), b.data(), a.data(), b.data(), a.data()};
    uint64_t keys[] = {base + 151, base + 1, 0, base + 149, base + 151};
    auto **packets = parquet_find_data_packets(nullptr, files, keys, 5);
    char *more[] = {raw.data(), a.data(), raw.data(), nullptr, raw.data(), raw.data()};
    uint64_t extra[] = {base + 90, base + 1, base, 0, 0, base + 90};
    auto **mixed = parquet_find_data_packets(nullptr, more, extra, 6);
    is_available = previous;
    file_manager = std::move(previous_manager);
    unlink(raw.c_str());
    unlink(a.c_str());
    unlink(b.c_str());
    rmdir(dir);
    NUTS_ASSERT(packets != nullptr);
    NUTS_TRUE(matches(packets[0], 151) && matches(packets[1], 1));
    NUTS_TRUE(!packets[2] && matches(packets[3], 149) && matches(packets[4], 151));
    for (int i = 0; i < 5; ++i)
        Packet{packets[i]};
    std::free(packets);
    NUTS_ASSERT(mixed != nullptr);
    NUTS_TRUE(matches(mixed[0], 90) && matches(mixed[1], 1) && matches(mixed[2], 0));
    NUTS_TRUE(!mixed[3] && !mixed[4] && matches(mixed[5], 90));
    for (int i = 0; i < 6; ++i)
        Packet{mixed[i]};
    std::free(mixed);
}

void metadata() {
    auto raw = fixture(Layout::raw);
    NUTS_TRUE(!marked(*raw->metadata()));
    auto rejected = [](Layout format, std::shared_ptr<arrow::KeyValueMetadata> tags) {
        auto file = fixture(format, -1, tags);
        try {
            (void)marked(*file->metadata());
            return false;
        } catch (const std::runtime_error &) {
            return true;
        }
    };
    auto tags = arrow::key_value_metadata({extra_key}, {"sparse-v99"});
    NUTS_TRUE(rejected(Layout::split, tags));
    tags = arrow::key_value_metadata({extra_key}, {sparse_tag});
    NUTS_TRUE(rejected(Layout::raw, tags)); // missing extra column
    tags->Append(key, version);
    NUTS_TRUE(rejected(Layout::split, tags)); // conflicting codecs
}

void damaged_segment() {
    auto file = fixture(Layout::split, 148);
    NUTS_ASSERT(marked(*file->metadata()));
    bool rejected = false;
    try {
        Packet p(points(*file, {base + 149}).at(0));
    } catch (const std::runtime_error &) {
        rejected = true;
    }
    NUTS_TRUE(rejected);
    // A later recovery point must remain independently readable.
    Packet recovered(points(*file, {base + 151}).at(0));
    NUTS_TRUE(matches(recovered.get(), 151));
}
} // namespace

NUTS_TESTS = {
    {"Archive point, multi-key and inclusive span reads", queries},
    {"Archive cross-file lookup order", cross_file_queries},
    {"Archive metadata and raw fallback", metadata},
    {"Archive corruption before a recovery point", damaged_segment},
    {nullptr, nullptr},
};
