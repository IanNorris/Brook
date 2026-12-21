// The formatter's by-value cursor and progress checks through the generated Rust interface.
// All buffers and writes in this test stay in host memory.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "rust_facade/BrkvolExt2Format.h"

#define CHECK(condition) do { if (!(condition)) { std::fprintf(stderr, "check failed: %s\n", #condition); return 1; } } while (false)

int main() {
    constexpr uint32_t ScratchBlocks = 48;
    constexpr uint32_t InodesPerGroup = 1024;
    constexpr uint64_t VolumeBlocks = 32768;
    constexpr uint32_t ExpectedWrites = 8;
    constexpr uint8_t Sentinel = 0xa5;
    const uint8_t uuid[16] = {1};
    const BrookRustForeignBytes identity{uuid, sizeof uuid};
    brook::BrkvolExt2Layout layout{};
    CHECK(brook::BrkvolExt2Plan(VolumeBlocks * brook::BrkvolExt2Block, InodesPerGroup, layout));
    const auto rustLayout = brook::rust_facade::ToRustLayout(layout);
    std::vector<uint8_t> scratch(ScratchBlocks * brook::BrkvolExt2Block, Sentinel);
    BrookRustForeignBytesMut working{scratch.data(), scratch.size()};
    const auto first = brook_rust_file_systems_brkvol_ext2_format_advance(
        rustLayout, identity, 0, ScratchBlocks, {}, working);
    CHECK(first.action == BrookRustBrkvolExt2FormatAction_Write);

    // Resume from the returned cursor with a layout that no longer passes validation.
    auto invalid = rustLayout;
    invalid.groups = 0;
    const auto prior = scratch;
    const auto refused = brook_rust_file_systems_brkvol_ext2_format_advance(
        invalid, identity, 0, ScratchBlocks, first.cursor, working);
    CHECK(refused.action == BrookRustBrkvolExt2FormatAction_Finished);
    CHECK(refused.result == BrookRustInvalidLayout);
    CHECK(refused.count == 0);
    CHECK(scratch == prior);

    // A valid resume must generate the same full descriptor block even in a fresh buffer.
    const auto expected = brook_rust_file_systems_brkvol_ext2_format_advance(
        rustLayout, identity, 0, ScratchBlocks, first.cursor, working);
    std::vector<uint8_t> fresh(scratch.size(), Sentinel);
    BrookRustForeignBytesMut freshWorking{fresh.data(), fresh.size()};
    const auto actual = brook_rust_file_systems_brkvol_ext2_format_advance(
        rustLayout, identity, 0, ScratchBlocks, first.cursor, freshWorking);
    CHECK(expected.action == BrookRustBrkvolExt2FormatAction_Write);
    CHECK(actual.action == expected.action && actual.block == expected.block && actual.count == expected.count);
    CHECK(actual.data_offset_bytes == expected.data_offset_bytes);
    CHECK(actual.count == 1);
    CHECK(actual.data_offset_bytes <= scratch.size() - brook::BrkvolExt2Block);
    const auto offset = static_cast<size_t>(actual.data_offset_bytes);
    CHECK(std::equal(fresh.begin() + offset, fresh.begin() + offset + brook::BrkvolExt2Block,
                     scratch.begin() + offset));

    // The real facade must progress through all writes. Returning success from every callback
    // ensures the facade itself must terminate even if a returned cursor were accidentally dropped.
    uint32_t writes = 0;
    const int result = brook::rust_facade::BrkvolExt2Format(layout, uuid, 0, scratch.data(), ScratchBlocks,
        [&](uint64_t, uint32_t, const uint8_t*) { ++writes; return true; });
    std::printf("format status %d, writes %u\n", result, writes);
    CHECK(result == 0);
    CHECK(writes == ExpectedWrites);
    std::puts("test_brkvol_ext2_boundary: ok");
    return 0;
}
