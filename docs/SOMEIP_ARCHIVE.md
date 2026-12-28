# SOME/IP archive stream 24

Enable `NNG_ENABLE_PARQUET` to register `SOMEIP_ARCHIVE_STREAM_ID`. The
stream reuses the raw in-memory callbacks. The caller selects
`WRITE_SOMEIP_ARCHIVE` when allocating the Parquet write object. Other write
types retain their existing storage contracts.

## Storage

One row represents one MQTT batch. A valid input has a big-endian 16-byte
envelope (timestamp, zero PDU ID, body size), followed by one or more complete
SOME/IP messages. The limit is 128 KiB. Only reassembled messages with
protocol version 1 are accepted. One invalid batch switches the entire write
to unmarked raw storage before the writer opens the file.

| Footer metadata | Physical data | Read path |
| --- | --- | --- |
| `nmq.someip.extra=sparse-v1-k150` | ts, data, extra | Split archive |
| `nmq.someip.archive=delta-ref-v1-k150-t16` | ts, data | Legacy delta/reference |
| Neither key | Original columns | Existing raw reader |

In a split archive, `data` contains a complete envelope and one 9-byte header
per payload. Each header holds a big-endian length (5 plus payload size),
Message ID and Message Type. Readers projecting only `ts,data` can decode any
row independently. Reconstructing the original full header requires `extra`.
See [the side column codec](../src/supplemental/nanolib/parquet/someip_extra.hpp)
for both modes and the gap encoding.

## Read contract

- Use the same file and physical row order for all columns. Every 150 rows,
  starting at row 0, the Session ID predictor resets. It tracks up to 4096
  Message IDs per segment. Untracked IDs always use zero as the base.
- Exchange reads in memory and restored archive reads both return full MQTT
  batches. Range reads include both endpoints and preserve physical order.
  The storage key can differ from the embedded Proxy timestamp.
- `parquet_find_data_packets` returns results in request order, including
  duplicate requests. A point lookup chooses the first matching row in the
  requested file. Missing entries are null. An entirely empty result returns
  null. Release each non-null packet's data, the packet and the pointer array.
- Unknown marker versions and invalid archive layouts fail closed. A damaged
  segment can be skipped when a request begins at a later recovery point.

## Local regression

Run from the repository root with Ninja, OpenSSL and compatible shared Arrow
and Parquet development libraries installed.

```sh
cmake -S . -B build-archive -G Ninja -DNNG_ENABLE_PARQUET=ON \
  -DENABLE_PARQUET_SHARED=ON -DNNG_ENABLE_QUIC=OFF -DNNG_TESTS=ON
cmake --build build-archive --parallel 4 --target \
  someip_archive_test someip_archive_reader_test
ctest --test-dir build-archive -R 'someip_archive.*test$' \
  --no-tests=error --output-on-failure
```
