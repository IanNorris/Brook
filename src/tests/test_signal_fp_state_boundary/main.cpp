// Caller-owned initialized synthetic snapshots only. No actual FP or signal operations.
#include <cstdio>
#include <cstring>
#define BROOK_HOST_TEST 1
#include "rust_facade/SignalFpState.h"

#define CHECK(condition) do { if (!(condition)) { std::fprintf(stderr,"check failed: %s\n",#condition); return 1; } } while (false)

int main() {
    using namespace brook;
    SignalFpImage input, output;
    memset(input.data,0xa5,sizeof(input.data));
    memset(output.data,0x5a,sizeof(output.data));
    SignalFpPut<uint32_t>(input.data,24,0x1fa0);
    SignalFpPut<uint64_t>(input.data,512,7);
    const auto original = input;
    CHECK(!brook_rust_processes_signal_fp_reset({output.data,sizeof(output.data)-1}));
    CHECK(!brook_rust_processes_signal_fp_export(
        {output.data,sizeof(output.data)},{input.data,sizeof(input.data)-1},7,0xffff));
    CHECK(!brook_rust_processes_signal_fp_import(
        {output.data,sizeof(output.data)},{input.data,sizeof(input.data)-1},512,7,0xffff));
    for (uint8_t byte : output.data) CHECK(byte == 0x5a);
    CHECK(!brook::rust_facade::SignalFpExport(input,input,7,0xffff));
    CHECK(!brook::rust_facade::SignalFpImport(input,input,512,7,0xffff));
    CHECK(memcmp(input.data,original.data,sizeof(input.data)) == 0);

    // An output may initially be uninitialized. Read only after successful normalization.
    SignalFpImage exported;
    CHECK(brook::rust_facade::SignalFpExport(exported,input,7,0xffff));
    CHECK(exported.data[5] == 0);
    for (size_t slot = 0; slot < 8; ++slot)
        for (size_t i = 10; i < 16; ++i) CHECK(exported.data[32+slot*16+i] == 0);
    for (size_t i = 416; i < 464; ++i) CHECK(exported.data[i] == 0);
    for (size_t i = 520; i < 576; ++i) CHECK(exported.data[i] == 0);
    for (size_t i = 836; i < sizeof(exported.data); ++i) CHECK(exported.data[i] == 0);
    CHECK(memcmp(input.data,original.data,sizeof(input.data)) == 0);

    SignalFpImage restored;
    CHECK(brook::rust_facade::SignalFpImport(restored,exported,836,7,0xffff));
    for (size_t i = 464; i < 512; ++i) CHECK(restored.data[i] == 0);
    for (size_t i = 832; i < sizeof(restored.data); ++i) CHECK(restored.data[i] == 0);
    const auto previous = restored;
    CHECK(!brook::rust_facade::SignalFpImport(restored,exported,835,7,0xffff));
    CHECK(memcmp(restored.data,previous.data,sizeof(restored.data)) == 0);
    CHECK(brook::rust_facade::SignalFpReset(output));
    CHECK(SignalFpGet<uint16_t>(output.data,0) == 0x037f);
    CHECK(SignalFpGet<uint32_t>(output.data,24) == 0x1f80);
    CHECK(SignalFpGet<uint64_t>(output.data,512) == 0);
    std::puts("test_signal_fp_state_boundary: ok");
    return 0;
}
