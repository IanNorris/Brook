#pragma once
#include "brook_rust.h"
#include "acpi_tables.h"

namespace brook::rust_facade {

inline bool AcpiDellNormalizeMadt(uint8_t* madt,uint32_t length) {
    return brook_rust_firmware_acpi_tables_normalize_madt({madt,length});
}
inline bool AcpiS5Available(AcpiS5Info info) {
    return brook_rust_firmware_acpi_tables_available(info.controls.pm1a);
}

// The callback owns every physical-memory read. This facade is also the
// boundary for caller-owned output buffers; Rust only sees initialized scratch.
class AcpiTableReader {
public:
    using Read=brook::AcpiTableReader::Read;
    static constexpr uint32_t MaximumTableBytes=brook::AcpiTableReader::MaximumTableBytes;
    static constexpr uint32_t MaximumRootBytes=brook::AcpiTableReader::MaximumRootBytes;
    bool Init(Read read,void* context,uint64_t rsdp) {
        read_=read;context_=context;state_={};
        auto step=DriveReader(brook_rust_firmware_acpi_tables_begin_initialize(rsdp));
        if(!step.succeeded)return false;
        state_=step.cursor.state;
        return true;
    }
    bool Copy(uint64_t at,void* output,uint32_t bytes) const {
        return read_ && output && brook_rust_firmware_acpi_tables_copy_allowed(at,bytes) &&
            read_(context_,at,output,bytes);
    }
    bool Header(uint64_t at,AcpiSdtHeader& out) const {
        return Copy(at,&out,sizeof(out)) && brook_rust_firmware_acpi_tables_header_valid(out.length);
    }
    bool ValidTable(uint64_t at,AcpiSdtHeader& out) const {
        return Header(at,out) && DriveReader(brook_rust_firmware_acpi_tables_begin_checksum(at,out.length)).succeeded;
    }
    bool Initialized() const {return brook_rust_firmware_acpi_tables_initialized(state_);}
    uint32_t RootEntryCount() const {return brook_rust_firmware_acpi_tables_root_count(state_);}
    uint64_t RootEntry(uint32_t index,AcpiSdtHeader* out=nullptr) const {
        return FinishLookup(DriveReader(brook_rust_firmware_acpi_tables_begin_lookup(
            state_,BrookRustAcpiReaderOperation_RootEntry,index,0)),out);
    }
    uint64_t Find(const char* signature,AcpiSdtHeader* out=nullptr) const {
        if(!signature || !Initialized())return 0;
        uint32_t encoded=0;
        __builtin_memcpy(&encoded,signature,sizeof(encoded));
        return FinishLookup(DriveReader(brook_rust_firmware_acpi_tables_begin_lookup(
            state_,BrookRustAcpiReaderOperation_Find,0,encoded)),out);
    }
    uint64_t Dsdt(AcpiSdtHeader* out=nullptr) const {
        auto result=Fadt(BrookRustAcpiFadtOperation_Dsdt);
        return FinishLookup(DriveReader(brook_rust_firmware_acpi_tables_begin_dsdt(result.address)),out);
    }
    bool CopyTable(uint64_t address,uint32_t offset,void* output,uint32_t bytes) const {
        AcpiSdtHeader header{};
        if(!output || !bytes || !ValidTable(address,header))return false;
        const auto at=brook_rust_firmware_acpi_tables_copy_address(address,header.length,offset,bytes);
        return at && Copy(at,output,bytes);
    }
    AcpiResetInfo Reset() const {
        const auto value=Fadt(BrookRustAcpiFadtOperation_Reset);
        return {value.available!=0,value.port,value.value,ResetReason(value.reason)};
    }
    AcpiPmTimerInfo PmTimer() const {
        const auto value=Fadt(BrookRustAcpiFadtOperation_Timer);
        return {value.available!=0,value.port,value.wide!=0};
    }
    AcpiSleepControls SleepControls(const char** reason=nullptr) const {
        const auto value=Fadt(BrookRustAcpiFadtOperation_Sleep);
        if(reason && value.reason!=BrookRustAcpiFadtReason_NoReason)*reason=SleepReason(value.reason);
        return {value.pm1a,value.pm1b};
    }
    AcpiLegacyPowerInfo LegacyPower() const {
        const auto value=Fadt(BrookRustAcpiFadtOperation_Legacy);
        return {value.address,value.sci,value.pm1a,value.pm1b,value.smi_command,value.acpi_enable};
    }
private:
    static constexpr uint32_t ScratchBytes=256;
    static_assert(sizeof(BrookRustAcpiReaderState)<=128);
    static_assert(sizeof(BrookRustAcpiReaderCursor)<=128);
    static_assert(sizeof(BrookRustAcpiFadtCursor)<=128);
    BrookRustAcpiReaderStep DriveReader(BrookRustAcpiReaderStep step) const {
        uint8_t scratch[ScratchBytes]{};
        while(step.read==1) {
            if(!step.length || step.length>sizeof(scratch))return {};
            bool success=Copy(step.physical,scratch,step.length);
            step=brook_rust_firmware_acpi_tables_advance(
                step.cursor,success,{scratch,success?step.length:0});
        }
        return step;
    }
    BrookRustAcpiFadtStep DriveFadt(BrookRustAcpiFadtStep step) const {
        uint8_t scratch[ScratchBytes]{};
        while(step.read==1) {
            if(!step.length || step.length>sizeof(scratch))return {};
            bool success=Copy(step.physical,scratch,step.length);
            step=brook_rust_firmware_acpi_tables_advance_fadt(
                step.cursor,success,{scratch,success?step.length:0});
        }
        return step;
    }
    static uint64_t FinishLookup(const BrookRustAcpiReaderStep& step,AcpiSdtHeader* out) {
        if(!step.succeeded)return 0;
        static_assert(sizeof(step.cursor.header)==sizeof(AcpiSdtHeader));
        if(out)__builtin_memcpy(out,step.cursor.header,sizeof(*out));
        return step.cursor.address;
    }
    BrookRustAcpiFadtOutcome Fadt(uint32_t operation) const {
        AcpiSdtHeader header{};
        const auto address=Find("FACP",&header);
        return DriveFadt(brook_rust_firmware_acpi_tables_begin_fadt(
            operation,address,header.length,header.revision)).outcome;
    }
    static const char* ResetReason(uint32_t reason) {
        switch(reason) {
        case BrookRustAcpiFadtReason_ResetUnavailable:return "FADT reset fields unavailable";
        case BrookRustAcpiFadtReason_ResetUnreadable:return "FADT reset fields unreadable";
        case BrookRustAcpiFadtReason_ResetUnsupported:return "Firmware does not advertise reset support";
        case BrookRustAcpiFadtReason_ResetGas:return "Firmware reset GAS is unsupported (requires byte System I/O)";
        case BrookRustAcpiFadtReason_ResetReady:return "FADT System I/O reset";
        default:return "No validated FADT reset register";
        }
    }
    static const char* SleepReason(uint32_t reason) {
        switch(reason) {
        case BrookRustAcpiFadtReason_SleepShort:return "S5: FADT is too short";
        case BrookRustAcpiFadtReason_SleepUnreadable:return "S5: FADT control fields unreadable";
        case BrookRustAcpiFadtReason_SleepReduced:return "S5: hardware-reduced FADT";
        case BrookRustAcpiFadtReason_SleepLength:return "S5: FADT PM1 control length is not two bytes";
        case BrookRustAcpiFadtReason_SleepControlA:return "S5: invalid or missing FADT PM1a control port";
        case BrookRustAcpiFadtReason_SleepControlB:return "S5: invalid or overlapping FADT PM1b control port";
        default:return "S5: no valid FADT";
        }
    }
    Read read_=nullptr;
    void* context_=nullptr;
    BrookRustAcpiReaderState state_{};
};
} // namespace brook::rust_facade
