// uefi - freestanding uefi (pe32+ efi_application) & legacy bios (16->32->64-bit mbr) generators

module;

#ifndef SABLE_BACKEND_WINDOWS
#define SABLE_BACKEND_WINDOWS 1
#endif
#ifndef SABLE_BACKEND_LINUX
#define SABLE_BACKEND_LINUX 1
#endif
#ifndef SABLE_BACKEND_UEFI
#define SABLE_BACKEND_UEFI 1
#endif
#if !SABLE_BACKEND_WINDOWS && !SABLE_BACKEND_LINUX && !SABLE_BACKEND_UEFI
#error "At least one Sable backend (SABLE_BACKEND_WINDOWS, SABLE_BACKEND_LINUX, SABLE_BACKEND_UEFI) must be enabled"
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef min
#undef max
#else
#include <cstdint>

using BYTE = std::uint8_t;
using WORD = std::uint16_t;
using DWORD = std::uint32_t;
using LONG = std::int32_t;
using ULONGLONG = std::uint64_t;

inline constexpr WORD  IMAGE_DOS_SIGNATURE = 0x5A4D;
inline constexpr DWORD IMAGE_NT_SIGNATURE  = 0x00004550;
inline constexpr WORD  IMAGE_FILE_MACHINE_AMD64 = 0x8664;
inline constexpr WORD  IMAGE_FILE_EXECUTABLE_IMAGE = 0x0002;
inline constexpr WORD  IMAGE_FILE_LARGE_ADDRESS_AWARE = 0x0020;
inline constexpr WORD  IMAGE_FILE_DLL = 0x2000;
inline constexpr WORD  IMAGE_NT_OPTIONAL_HDR64_MAGIC = 0x020B;
inline constexpr WORD  IMAGE_SUBSYSTEM_WINDOWS_GUI = 2;
inline constexpr WORD  IMAGE_SUBSYSTEM_WINDOWS_CUI = 3;
inline constexpr WORD  IMAGE_SUBSYSTEM_EFI_APPLICATION = 10;
inline constexpr WORD  IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE = 0x0040;
inline constexpr WORD  IMAGE_DLLCHARACTERISTICS_NX_COMPAT = 0x0100;
inline constexpr DWORD IMAGE_NUMBEROF_DIRECTORY_ENTRIES = 16;
inline constexpr DWORD IMAGE_DIRECTORY_ENTRY_IMPORT = 1;
inline constexpr DWORD IMAGE_DIRECTORY_ENTRY_BASERELOC = 5;
inline constexpr DWORD IMAGE_DIRECTORY_ENTRY_IAT = 12;
inline constexpr DWORD IMAGE_SCN_CNT_CODE = 0x00000020;
inline constexpr DWORD IMAGE_SCN_CNT_INITIALIZED_DATA = 0x00000040;
inline constexpr DWORD IMAGE_SCN_MEM_DISCARDABLE = 0x02000000;
inline constexpr DWORD IMAGE_SCN_MEM_EXECUTE = 0x20000000;
inline constexpr DWORD IMAGE_SCN_MEM_READ = 0x40000000;
inline constexpr DWORD IMAGE_SCN_MEM_WRITE = 0x80000000;

#pragma pack(push, 1)
struct IMAGE_DOS_HEADER {
    WORD e_magic;
    WORD e_cblp;
    WORD e_cp;
    WORD e_crlc;
    WORD e_cparhdr;
    WORD e_minalloc;
    WORD e_maxalloc;
    WORD e_ss;
    WORD e_sp;
    WORD e_csum;
    WORD e_ip;
    WORD e_cs;
    WORD e_lfarlc;
    WORD e_ovno;
    WORD e_res[4];
    WORD e_oemid;
    WORD e_oeminfo;
    WORD e_res2[10];
    LONG e_lfanew;
};

struct IMAGE_FILE_HEADER {
    WORD  Machine;
    WORD  NumberOfSections;
    DWORD TimeDateStamp;
    DWORD PointerToSymbolTable;
    DWORD NumberOfSymbols;
    WORD  SizeOfOptionalHeader;
    WORD  Characteristics;
};

struct IMAGE_DATA_DIRECTORY {
    DWORD VirtualAddress;
    DWORD Size;
};

struct IMAGE_OPTIONAL_HEADER64 {
    WORD  Magic;
    BYTE  MajorLinkerVersion;
    BYTE  MinorLinkerVersion;
    DWORD SizeOfCode;
    DWORD SizeOfInitializedData;
    DWORD SizeOfUninitializedData;
    DWORD AddressOfEntryPoint;
    DWORD BaseOfCode;
    ULONGLONG ImageBase;
    DWORD SectionAlignment;
    DWORD FileAlignment;
    WORD  MajorOperatingSystemVersion;
    WORD  MinorOperatingSystemVersion;
    WORD  MajorImageVersion;
    WORD  MinorImageVersion;
    WORD  MajorSubsystemVersion;
    WORD  MinorSubsystemVersion;
    DWORD Win32VersionValue;
    DWORD SizeOfImage;
    DWORD SizeOfHeaders;
    DWORD CheckSum;
    WORD  Subsystem;
    WORD  DllCharacteristics;
    ULONGLONG SizeOfStackReserve;
    ULONGLONG SizeOfStackCommit;
    ULONGLONG SizeOfHeapReserve;
    ULONGLONG SizeOfHeapCommit;
    DWORD LoaderFlags;
    DWORD NumberOfRvaAndSizes;
    IMAGE_DATA_DIRECTORY DataDirectory[IMAGE_NUMBEROF_DIRECTORY_ENTRIES];
};

struct IMAGE_SECTION_HEADER {
    BYTE Name[8];
    union {
        DWORD PhysicalAddress;
        DWORD VirtualSize;
    } Misc;
    DWORD VirtualAddress;
    DWORD SizeOfRawData;
    DWORD PointerToRawData;
    DWORD PointerToRelocations;
    DWORD PointerToLinenumbers;
    WORD  NumberOfRelocations;
    WORD  NumberOfLinenumbers;
    DWORD Characteristics;
};

struct IMAGE_IMPORT_DESCRIPTOR {
    union {
        DWORD Characteristics;
        DWORD OriginalFirstThunk;
    };
    DWORD TimeDateStamp;
    DWORD ForwarderChain;
    DWORD Name;
    DWORD FirstThunk;
};
#pragma pack(pop)

static_assert(sizeof(IMAGE_DOS_HEADER) == 64);
static_assert(sizeof(IMAGE_FILE_HEADER) == 20);
static_assert(sizeof(IMAGE_OPTIONAL_HEADER64) == 240);
static_assert(sizeof(IMAGE_SECTION_HEADER) == 40);
static_assert(sizeof(IMAGE_IMPORT_DESCRIPTOR) == 20);
#endif

#ifndef IMAGE_SUBSYSTEM_EFI_APPLICATION
#define IMAGE_SUBSYSTEM_EFI_APPLICATION 10
#endif

#include <cstring>
#include <cstdint>
#include <ctime>
#include <limits>

export module sable.uefi;

import sable.ast;
import sable.types;
import std;

#if SABLE_BACKEND_UEFI

export namespace sable::uefi {

using sable::iat_slot;
namespace iat_idx = sable::iat_idx;
namespace iat = sable::iat;
using sable::IatFixup;
using sable::LineMapEntry;

struct GenerateConfig {
    std::vector<std::uint8_t> code;
    std::size_t main_offset = 0;
    std::vector<IatFixup> iat_fixups;
    std::string debug_source;
    std::vector<LineMapEntry> line_map;
    ast::HealingMode healing_mode = ast::HealingMode::Off;
    bool writable_text = false;
};

// shared low-level emitter helpers for uefi & bios freestanding backends
namespace detail {
    inline std::size_t align_up(std::size_t v, std::size_t a) { return (v + a - 1) & ~(a - 1); }
    inline void pad_to(std::vector<std::uint8_t>& v, std::size_t s) { if (v.size() < s) v.resize(s, 0); }

    template<typename T>
    inline void append(std::vector<std::uint8_t>& v, const T& t) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(&t);
        v.insert(v.end(), p, p + sizeof(T));
    }

    inline void emit8(std::vector<std::uint8_t>& v, std::uint8_t b) { v.push_back(b); }
    inline void emit16(std::vector<std::uint8_t>& v, std::uint16_t w) {
        v.push_back(static_cast<std::uint8_t>(w & 0xFF));
        v.push_back(static_cast<std::uint8_t>((w >> 8) & 0xFF));
    }
    inline void emit32(std::vector<std::uint8_t>& v, std::uint32_t d) {
        v.push_back(static_cast<std::uint8_t>(d & 0xFF));
        v.push_back(static_cast<std::uint8_t>((d >> 8) & 0xFF));
        v.push_back(static_cast<std::uint8_t>((d >> 16) & 0xFF));
        v.push_back(static_cast<std::uint8_t>((d >> 24) & 0xFF));
    }

    inline std::int32_t checked_rel32(std::int64_t delta, const char* what) {
        if (delta < (std::numeric_limits<std::int32_t>::min)() ||
            delta > (std::numeric_limits<std::int32_t>::max)()) {
            throw std::overflow_error(std::format("{} rel32 overflow: {}", what, delta));
        }
        return static_cast<std::int32_t>(delta);
    }

    inline std::int8_t checked_rel8(std::int64_t delta, const char* what) {
        if (delta < -128 || delta > 127) {
            throw std::overflow_error(std::format("{} rel8 overflow: {}", what, delta));
        }
        return static_cast<std::int8_t>(delta);
    }

    inline void patch8(std::vector<std::uint8_t>& code, std::size_t fixup_pos, const char* what) {
        std::int64_t delta = static_cast<std::int64_t>(code.size()) - static_cast<std::int64_t>(fixup_pos + 1);
        code[fixup_pos] = static_cast<std::uint8_t>(checked_rel8(delta, what));
    }

    inline void emit_call_local(std::vector<std::uint8_t>& code, std::size_t target_offset, const char* what) {
        std::size_t pos = code.size();
        std::int32_t rel = checked_rel32(
            static_cast<std::int64_t>(target_offset) - static_cast<std::int64_t>(pos + 5), what);
        emit8(code, 0xE8);
        emit32(code, static_cast<std::uint32_t>(rel));
    }

    // emit com1 (0x3f8) single-byte output: expects byte in al; clobbers dx, r10b
    inline void emit_serial_putc_al(std::vector<std::uint8_t>& code) {
        emit8(code, 0x41); emit8(code, 0x88); emit8(code, 0xC2); // mov r10b, al
        emit8(code, 0x66); emit8(code, 0xBA); emit16(code, 0x03FD); // mov dx, 0x3fd (lsr)
        std::size_t wait_tx = code.size();
        emit8(code, 0xEC); // in al, dx
        emit8(code, 0xA8); emit8(code, 0x20); // test al, 0x20 (thre)
        emit8(code, 0x74);
        emit8(code, static_cast<std::uint8_t>(checked_rel8(
            static_cast<std::int64_t>(wait_tx) - static_cast<std::int64_t>(code.size() + 1), "serial wait")));
        emit8(code, 0x66); emit8(code, 0xBA); emit16(code, 0x03F8); // mov dx, 0x3f8 (thr)
        emit8(code, 0x44); emit8(code, 0x88); emit8(code, 0xD0); // mov al, r10b
        emit8(code, 0xEE); // out dx, al
    }

    // emit com1 (0x3f8) uart init (115200 8n1)
    inline void emit_serial_init(std::vector<std::uint8_t>& code) {
        auto outb = [&](std::uint16_t port, std::uint8_t val) {
            emit8(code, 0x66); emit8(code, 0xBA); emit16(code, port); // mov dx, port
            emit8(code, 0xB0); emit8(code, val); // mov al, val
            emit8(code, 0xEE); // out dx, al
        };
        outb(0x3F9, 0x00); // disable interrupts
        outb(0x3FB, 0x80); // enable dlab
        outb(0x3F8, 0x01); // 115200 baud low
        outb(0x3F9, 0x00); // high
        outb(0x3FB, 0x03); // 8n1
        outb(0x3FA, 0xC7); // enable fifo
        outb(0x3FC, 0x0B); // rts/dsr set
    }

    // emit freestanding print_hex(uint64_t rcx) calling print_offset
    inline void build_freestanding_print_hex(std::vector<std::uint8_t>& code, std::size_t print_offset) {
        emit8(code, 0x56); // push rsi
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x38); // sub rsp, 0x38 (shadow + 24 buf)
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xC8); // mov rax, rcx
        emit8(code, 0xC6); emit8(code, 0x44); emit8(code, 0x24); emit8(code, 0x30); emit8(code, 0x00); // [rsp+0x30] = nul
        emit8(code, 0x48); emit8(code, 0x8D); emit8(code, 0x74); emit8(code, 0x24); emit8(code, 0x2F); // lea rsi, [rsp+0x2f]
        emit8(code, 0xB9); emit32(code, 16);
        std::size_t loop = code.size();
        emit8(code, 0x89); emit8(code, 0xC2);
        emit8(code, 0x83); emit8(code, 0xE2); emit8(code, 0x0F);
        emit8(code, 0x83); emit8(code, 0xFA); emit8(code, 0x0A);
        emit8(code, 0x72); std::size_t jb_dig = code.size(); emit8(code, 0);
        emit8(code, 0x83); emit8(code, 0xC2); emit8(code, 'A' - 10 - '0');
        patch8(code, jb_dig, "uefi hex dig");
        emit8(code, 0x83); emit8(code, 0xC2); emit8(code, '0');
        emit8(code, 0x88); emit8(code, 0x16);
        emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xCE);
        emit8(code, 0x48); emit8(code, 0xC1); emit8(code, 0xE8); emit8(code, 0x04);
        emit8(code, 0xFF); emit8(code, 0xC9);
        emit8(code, 0x75);
        emit8(code, static_cast<std::uint8_t>(checked_rel8(
            static_cast<std::int64_t>(loop) - static_cast<std::int64_t>(code.size() + 1), "uefi hex loop")));
        emit8(code, 0x48); emit8(code, 0x8D); emit8(code, 0x4C); emit8(code, 0x24); emit8(code, 0x20); // lea rcx, [rsp+0x20]
        emit_call_local(code, print_offset, "uefi print_hex -> print");
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC4); emit8(code, 0x38);
        emit8(code, 0x5E);
        emit8(code, 0xC3);
    }
}

// uefi pe32+ application generator (.efi)
class UefiImageGenerator {
public:
    static constexpr std::size_t FILE_ALIGN = 0x200;
    static constexpr std::size_t SECT_ALIGN = 0x1000;
    static constexpr std::size_t HEADER_SIZE = 0x400;
    static constexpr std::size_t TEXT_RVA = 0x1000;

    static constexpr std::size_t ENTRY_SIZE = startup_layout::UEFI_ENTRY_SIZE;
    static constexpr std::size_t PRINT_OFFSET = startup_layout::UEFI_PRINT_OFFSET;
    static constexpr std::size_t PRINT_SIZE = startup_layout::UEFI_PRINT_SIZE;
    static constexpr std::size_t SET_TITLE_OFFSET = startup_layout::UEFI_SET_TITLE_OFFSET;
    static constexpr std::size_t ALLOC_CONSOLE_OFFSET = startup_layout::UEFI_ALLOC_CONSOLE_OFFSET;
    static constexpr std::size_t PRINT_HEX_OFFSET = startup_layout::UEFI_PRINT_HEX_OFFSET;
    static constexpr std::size_t CRASH_HANDLER_OFFSET = startup_layout::UEFI_CRASH_HANDLER_OFFSET;
    static constexpr std::size_t CRASH_HANDLER_SIZE = 0x60;
    static constexpr std::size_t RT_SHIMS_SIZE = 0x280;

    // .data layout:
    // [0x000..0x0ff] 32 x 8-byte freestanding runtime pointers (populated rip-relatively at efimain)
    // [0x100] efi_handle imagehandle
    // [0x108] efi_system_table* systemtable
    static constexpr std::size_t DATA_IMAGE_HANDLE_OFF = 0x100;
    static constexpr std::size_t DATA_SYSTEM_TABLE_OFF = 0x108;
    static constexpr std::size_t DATA_RAW_SIZE = 0x200;

    struct Layout {
        std::size_t rt_shims_offset;
        std::size_t startup_code_size;
    };

    static Layout compute_layout([[maybe_unused]] bool debug_mode = false) {
        Layout layout{};
        layout.rt_shims_offset = detail::align_up(CRASH_HANDLER_OFFSET + CRASH_HANDLER_SIZE, 16);
        layout.startup_code_size = detail::align_up(layout.rt_shims_offset + RT_SHIMS_SIZE, 16);
        return layout;
    }

    std::vector<std::uint8_t> generate(const GenerateConfig& cfg) {
        auto user_code = cfg.code;
        auto layout = compute_layout(cfg.healing_mode != ast::HealingMode::Off);
        std::size_t user_code_offset = layout.startup_code_size;

        std::size_t estimated_text = user_code_offset + user_code.size();
        std::size_t text_pages = (estimated_text + SECT_ALIGN - 1) / SECT_ALIGN;
        std::size_t data_rva = TEXT_RVA + text_pages * SECT_ALIGN;
        std::size_t reloc_rva = data_rva + SECT_ALIGN;

        // patch iat fixups in user_code -> rip-relative into .data[iat_offset]
        for (const auto& fixup : cfg.iat_fixups) {
            if (fixup.patch_site + 4 > user_code.size()) {
                throw std::logic_error("UEFI IAT fixup extends past user code");
            }
            std::size_t iat_rva = data_rva + fixup.iat_offset;
            std::size_t code_rva = TEXT_RVA + user_code_offset + fixup.patch_site + 4;
            std::int32_t disp = detail::checked_rel32(
                static_cast<std::int64_t>(iat_rva) - static_cast<std::int64_t>(code_rva),
                "UEFI IAT fixup");
            user_code[fixup.patch_site + 0] = static_cast<std::uint8_t>(disp & 0xFF);
            user_code[fixup.patch_site + 1] = static_cast<std::uint8_t>((disp >> 8) & 0xFF);
            user_code[fixup.patch_site + 2] = static_cast<std::uint8_t>((disp >> 16) & 0xFF);
            user_code[fixup.patch_site + 3] = static_cast<std::uint8_t>((disp >> 24) & 0xFF);
        }

        auto text = build_code(user_code, cfg.main_offset, data_rva, layout);
        std::size_t text_file_sz = detail::align_up(text.size(), FILE_ALIGN);
        std::size_t data_file_sz = detail::align_up(DATA_RAW_SIZE, FILE_ALIGN);
        constexpr std::size_t reloc_raw_size = 8;
        std::size_t reloc_file_sz = detail::align_up(reloc_raw_size, FILE_ALIGN);

        std::size_t image_size = reloc_rva + SECT_ALIGN;

        std::vector<std::uint8_t> efi;
        IMAGE_DOS_HEADER dos{};
        dos.e_magic = IMAGE_DOS_SIGNATURE;
        dos.e_lfanew = 0x80;
        detail::append(efi, dos);
        detail::pad_to(efi, 0x80);
        detail::append(efi, static_cast<DWORD>(IMAGE_NT_SIGNATURE));

        IMAGE_FILE_HEADER fh{};
        fh.Machine = IMAGE_FILE_MACHINE_AMD64;
        fh.NumberOfSections = 3; // .text, .data, .reloc
        fh.TimeDateStamp = static_cast<DWORD>(std::time(nullptr));
        fh.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64);
        fh.Characteristics = IMAGE_FILE_EXECUTABLE_IMAGE | IMAGE_FILE_LARGE_ADDRESS_AWARE;
        detail::append(efi, fh);

        IMAGE_OPTIONAL_HEADER64 opt{};
        opt.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
        opt.MajorLinkerVersion = 14;
        opt.SizeOfCode = static_cast<DWORD>(text_file_sz);
        opt.SizeOfInitializedData = static_cast<DWORD>(data_file_sz + reloc_file_sz);
        opt.AddressOfEntryPoint = static_cast<DWORD>(TEXT_RVA);
        opt.BaseOfCode = static_cast<DWORD>(TEXT_RVA);
        opt.ImageBase = 0x10000000ULL;
        opt.SectionAlignment = static_cast<DWORD>(SECT_ALIGN);
        opt.FileAlignment = static_cast<DWORD>(FILE_ALIGN);
        opt.SizeOfImage = static_cast<DWORD>(image_size);
        opt.SizeOfHeaders = static_cast<DWORD>(HEADER_SIZE);
        opt.Subsystem = IMAGE_SUBSYSTEM_EFI_APPLICATION; // 10
        opt.DllCharacteristics = IMAGE_DLLCHARACTERISTICS_NX_COMPAT;
        opt.SizeOfStackReserve = 0x100000;
        opt.SizeOfStackCommit = 0x1000;
        opt.SizeOfHeapReserve = 0x100000;
        opt.SizeOfHeapCommit = 0x1000;
        opt.NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
        opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC].VirtualAddress = static_cast<DWORD>(reloc_rva);
        opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC].Size = static_cast<DWORD>(reloc_raw_size);
        detail::append(efi, opt);

        IMAGE_SECTION_HEADER text_sh{};
        std::memcpy(text_sh.Name, ".text", 5);
        text_sh.Misc.VirtualSize = static_cast<DWORD>(text.size());
        text_sh.VirtualAddress = static_cast<DWORD>(TEXT_RVA);
        text_sh.SizeOfRawData = static_cast<DWORD>(text_file_sz);
        text_sh.PointerToRawData = static_cast<DWORD>(HEADER_SIZE);
        text_sh.Characteristics = IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ;
        if (cfg.writable_text) text_sh.Characteristics |= IMAGE_SCN_MEM_WRITE;
        detail::append(efi, text_sh);

        IMAGE_SECTION_HEADER data_sh{};
        std::memcpy(data_sh.Name, ".data", 5);
        data_sh.Misc.VirtualSize = static_cast<DWORD>(DATA_RAW_SIZE);
        data_sh.VirtualAddress = static_cast<DWORD>(data_rva);
        data_sh.SizeOfRawData = static_cast<DWORD>(data_file_sz);
        data_sh.PointerToRawData = static_cast<DWORD>(HEADER_SIZE + text_file_sz);
        data_sh.Characteristics = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE;
        detail::append(efi, data_sh);

        IMAGE_SECTION_HEADER reloc_sh{};
        std::memcpy(reloc_sh.Name, ".reloc", 6);
        reloc_sh.Misc.VirtualSize = static_cast<DWORD>(reloc_raw_size);
        reloc_sh.VirtualAddress = static_cast<DWORD>(reloc_rva);
        reloc_sh.SizeOfRawData = static_cast<DWORD>(reloc_file_sz);
        reloc_sh.PointerToRawData = static_cast<DWORD>(HEADER_SIZE + text_file_sz + data_file_sz);
        reloc_sh.Characteristics = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_DISCARDABLE | IMAGE_SCN_MEM_READ;
        detail::append(efi, reloc_sh);

        detail::pad_to(efi, HEADER_SIZE);
        efi.insert(efi.end(), text.begin(), text.end());
        detail::pad_to(efi, HEADER_SIZE + text_file_sz);
        // .data (zeroed; populated rip-relatively at efimain)
        detail::pad_to(efi, HEADER_SIZE + text_file_sz + data_file_sz);
        // .reloc (empty base reloc block since all code/table refs are rip-relative)
        detail::emit32(efi, static_cast<std::uint32_t>(TEXT_RVA));
        detail::emit32(efi, 8);
        detail::pad_to(efi, HEADER_SIZE + text_file_sz + data_file_sz + reloc_file_sz);
        return efi;
    }

    static std::vector<std::string> validate_uefi(const std::vector<std::uint8_t>& data) {
        std::vector<std::string> errors;
        if (data.size() < 0x180) {
            errors.push_back("UEFI image too small");
            return errors;
        }
        IMAGE_DOS_HEADER dos{};
        std::memcpy(&dos, data.data(), sizeof(dos));
        if (dos.e_magic != IMAGE_DOS_SIGNATURE) {
            errors.push_back("UEFI bad DOS signature");
            return errors;
        }
        IMAGE_OPTIONAL_HEADER64 opt{};
        std::memcpy(&opt, data.data() + dos.e_lfanew + 4 + sizeof(IMAGE_FILE_HEADER), sizeof(opt));
        if (opt.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
            errors.push_back("UEFI bad PE32+ magic");
        }
        if (opt.Subsystem != IMAGE_SUBSYSTEM_EFI_APPLICATION) {
            errors.push_back("UEFI subsystem is not EFI_APPLICATION (10)");
        }
        return errors;
    }

private:
    static void emit_rip_store_qword(std::vector<std::uint8_t>& code, std::size_t dst_rva, std::uint8_t reg_code) {
        // mov [rip + disp32], reg (rex.w 89 modrm)
        std::size_t rip = TEXT_RVA + code.size() + 7;
        std::int32_t disp = detail::checked_rel32(
            static_cast<std::int64_t>(dst_rva) - static_cast<std::int64_t>(rip), "UEFI rip store");
        detail::emit8(code, 0x48);
        detail::emit8(code, 0x89);
        detail::emit8(code, static_cast<std::uint8_t>((reg_code << 3) | 0x05));
        detail::emit32(code, static_cast<std::uint32_t>(disp));
    }

    static void emit_rip_load_rax(std::vector<std::uint8_t>& code, std::size_t src_rva) {
        std::size_t rip = TEXT_RVA + code.size() + 7;
        std::int32_t disp = detail::checked_rel32(
            static_cast<std::int64_t>(src_rva) - static_cast<std::int64_t>(rip), "UEFI rip load");
        detail::emit8(code, 0x48); detail::emit8(code, 0x8B); detail::emit8(code, 0x05);
        detail::emit32(code, static_cast<std::uint32_t>(disp));
    }

    static void emit_rip_lea_rax(std::vector<std::uint8_t>& code, std::size_t target_rva) {
        std::size_t rip = TEXT_RVA + code.size() + 7;
        std::int32_t disp = detail::checked_rel32(
            static_cast<std::int64_t>(target_rva) - static_cast<std::int64_t>(rip), "UEFI rip lea");
        detail::emit8(code, 0x48); detail::emit8(code, 0x8D); detail::emit8(code, 0x05);
        detail::emit32(code, static_cast<std::uint32_t>(disp));
    }

    std::vector<std::uint8_t> build_code(
        const std::vector<std::uint8_t>& user_code,
        std::size_t main_offset,
        std::size_t data_rva,
        const Layout& layout
    ) {
        std::vector<std::uint8_t> code;
        std::size_t user_code_offset = layout.startup_code_size;

        // efimain(efi_handle imagehandle [rcx], efi_system_table* systemtable [rdx])
        // reserve space at 0..entry_size; we emit efimain after we know shim offsets, so jump to init or patch!
        // even cleaner: reserve entry_size, emit print/hex/shims first? no, we know exact offset of init_table helper!
        // put init_table helper inside rt_shims_offset!
        detail::emit8(code, 0x55);                                                 // push rbp
        detail::emit8(code, 0x48); detail::emit8(code, 0x89); detail::emit8(code, 0xE5); // mov rbp, rsp
        detail::emit8(code, 0x48); detail::emit8(code, 0x83); detail::emit8(code, 0xEC); detail::emit8(code, 0x20); // sub rsp, 0x20

        // save imagehandle (rcx) and systemtable (rdx) in .data
        emit_rip_store_qword(code, data_rva + DATA_IMAGE_HANDLE_OFF, 1); // rcx
        emit_rip_store_qword(code, data_rva + DATA_SYSTEM_TABLE_OFF, 2); // rdx

        // call rt_init (at layout.rt_shims_offset) to init com1 + populate .data runtime pointer table
        detail::emit_call_local(code, layout.rt_shims_offset, "UEFI rt_init call");

        // call user main()
        detail::emit_call_local(code, user_code_offset + main_offset, "UEFI main call");

        // return efi_success (0)
        detail::emit8(code, 0x31); detail::emit8(code, 0xC0); // xor eax, eax
        detail::emit8(code, 0x48); detail::emit8(code, 0x83); detail::emit8(code, 0xC4); detail::emit8(code, 0x20);
        detail::emit8(code, 0x5D);
        detail::emit8(code, 0xC3);

        if (code.size() > ENTRY_SIZE) {
            throw std::overflow_error("UEFI EfiMain overflowed slot");
        }
        while (code.size() < PRINT_OFFSET) detail::emit8(code, 0xCC);

        // print_impl(const char* rcx): outputs to com1 serial and systemtable->conout->outputstring
        std::size_t print_start = code.size();
        {
            detail::emit8(code, 0x53); // push rbx (str ptr)
            detail::emit8(code, 0x56); // push rsi (conout*)
            detail::emit8(code, 0x48); detail::emit8(code, 0x83); detail::emit8(code, 0xEC); detail::emit8(code, 0x38); // shadow + 8-byte utf16 buf at [rsp+0x28]
            detail::emit8(code, 0x48); detail::emit8(code, 0x89); detail::emit8(code, 0xCB); // rbx = rcx
            detail::emit8(code, 0x48); detail::emit8(code, 0x85); detail::emit8(code, 0xDB);
            detail::emit8(code, 0x0F); detail::emit8(code, 0x84); std::size_t jz_done = code.size(); detail::emit32(code, 0);

            // load conout* = systemtable->conout ([systemtable + 0x40]) into rsi
            emit_rip_load_rax(code, data_rva + DATA_SYSTEM_TABLE_OFF);
            detail::emit8(code, 0x31); detail::emit8(code, 0xF6); // xor esi, esi
            detail::emit8(code, 0x48); detail::emit8(code, 0x85); detail::emit8(code, 0xC0);
            detail::emit8(code, 0x74); detail::emit8(code, 0x04);
            detail::emit8(code, 0x48); detail::emit8(code, 0x8B); detail::emit8(code, 0x70); detail::emit8(code, 0x40); // mov rsi, [rax+0x40]

            std::size_t loop = code.size();
            detail::emit8(code, 0x0F); detail::emit8(code, 0xB6); detail::emit8(code, 0x03); // movzx eax, byte [rbx]
            detail::emit8(code, 0x84); detail::emit8(code, 0xC0); // test al, al
            detail::emit8(code, 0x74); std::size_t jz_end = code.size(); detail::emit8(code, 0);

            // if conout != null: emit via conout->outputstring (which drives both gop & serial in ovmf).
            // otherwise (headless / post-exitbootservices): fall back to raw com1 serial.
            detail::emit8(code, 0x48); detail::emit8(code, 0x85); detail::emit8(code, 0xF6);
            detail::emit8(code, 0x74); std::size_t use_serial = code.size(); detail::emit8(code, 0);

            // conout path: if '\n', send '\r' first
            detail::emit8(code, 0x3C); detail::emit8(code, '\n');
            detail::emit8(code, 0x75); std::size_t con_not_nl = code.size(); detail::emit8(code, 0);
            detail::emit8(code, 0xC7); detail::emit8(code, 0x44); detail::emit8(code, 0x24); detail::emit8(code, 0x28); detail::emit32(code, 0x0000000D);
            detail::emit8(code, 0x48); detail::emit8(code, 0x89); detail::emit8(code, 0xF1);
            detail::emit8(code, 0x48); detail::emit8(code, 0x8D); detail::emit8(code, 0x54); detail::emit8(code, 0x24); detail::emit8(code, 0x28);
            detail::emit8(code, 0xFF); detail::emit8(code, 0x56); detail::emit8(code, 0x08);
            detail::emit8(code, 0x0F); detail::emit8(code, 0xB6); detail::emit8(code, 0x03);
            detail::patch8(code, con_not_nl, "con not nl");
            detail::emit8(code, 0x89); detail::emit8(code, 0x44); detail::emit8(code, 0x24); detail::emit8(code, 0x28);
            detail::emit8(code, 0x48); detail::emit8(code, 0x89); detail::emit8(code, 0xF1);
            detail::emit8(code, 0x48); detail::emit8(code, 0x8D); detail::emit8(code, 0x54); detail::emit8(code, 0x24); detail::emit8(code, 0x28);
            detail::emit8(code, 0xFF); detail::emit8(code, 0x56); detail::emit8(code, 0x08);
            detail::emit8(code, 0xEB); std::size_t done_char = code.size(); detail::emit8(code, 0);

            // serial fallback path (conout == null)
            detail::patch8(code, use_serial, "use serial");
            detail::emit8(code, 0x3C); detail::emit8(code, '\n');
            detail::emit8(code, 0x75); std::size_t ser_not_nl = code.size(); detail::emit8(code, 0);
            detail::emit8(code, 0xB0); detail::emit8(code, '\r');
            detail::emit_serial_putc_al(code);
            detail::emit8(code, 0xB0); detail::emit8(code, '\n');
            detail::patch8(code, ser_not_nl, "ser not nl");
            detail::emit_serial_putc_al(code);
            detail::patch8(code, done_char, "done char");

            detail::emit8(code, 0x48); detail::emit8(code, 0xFF); detail::emit8(code, 0xC3); // inc rbx
            detail::emit8(code, 0xEB);
            detail::emit8(code, static_cast<std::uint8_t>(detail::checked_rel8(
                static_cast<std::int64_t>(loop) - static_cast<std::int64_t>(code.size() + 1), "uefi print loop")));

            detail::patch8(code, jz_end, "uefi print end");
            std::int32_t rel_done = detail::checked_rel32(
                static_cast<std::int64_t>(code.size()) - static_cast<std::int64_t>(jz_done + 4), "uefi print null");
            code[jz_done + 0] = static_cast<std::uint8_t>(rel_done & 0xFF);
            code[jz_done + 1] = static_cast<std::uint8_t>((rel_done >> 8) & 0xFF);
            code[jz_done + 2] = static_cast<std::uint8_t>((rel_done >> 16) & 0xFF);
            code[jz_done + 3] = static_cast<std::uint8_t>((rel_done >> 24) & 0xFF);

            detail::emit8(code, 0x48); detail::emit8(code, 0x83); detail::emit8(code, 0xC4); detail::emit8(code, 0x38);
            detail::emit8(code, 0x5E);
            detail::emit8(code, 0x5B);
            detail::emit8(code, 0xC3);
        }
        if (code.size() - print_start > PRINT_SIZE) {
            throw std::overflow_error(std::format("UEFI print_impl overflowed: {} > {}", code.size() - print_start, PRINT_SIZE));
        }
        while (code.size() < SET_TITLE_OFFSET) detail::emit8(code, 0xCC);
        detail::emit8(code, 0xC3); // set_title no-op
        while (code.size() < ALLOC_CONSOLE_OFFSET) detail::emit8(code, 0xCC);
        detail::emit8(code, 0xB8); detail::emit32(code, 1); detail::emit8(code, 0xC3);
        while (code.size() < PRINT_HEX_OFFSET) detail::emit8(code, 0xCC);
        detail::build_freestanding_print_hex(code, PRINT_OFFSET);
        while (code.size() < CRASH_HANDLER_OFFSET) detail::emit8(code, 0xCC);
        // minimal freestanding crash handler: cli; hlt loop
        detail::emit8(code, 0xFA); detail::emit8(code, 0xF4); detail::emit8(code, 0xEB); detail::emit8(code, 0xFC);
        while (code.size() < layout.rt_shims_offset) detail::emit8(code, 0xCC);

        // uefi runtime shims & table init
        // jump over shims? no: rt_init is at layout.rt_shims_offset, and we jump over the 6 tiny shims or place rt_init first!
        // place a 5-byte jmp to rt_init body after the shims, or emit shims after rt_init with forward-patched lea!
        // even cleaner: jump over the shims at rt_shims_offset -> rt_init is right after shims!
        detail::emit8(code, 0xE9); std::size_t jmp_to_init = code.size(); detail::emit32(code, 0);

        // shim_ret0
        std::size_t off_ret0 = code.size();
        detail::emit8(code, 0x31); detail::emit8(code, 0xC0); detail::emit8(code, 0xC3);

        // shim_ret1 (getprocessheap, etc.)
        std::size_t off_ret1 = code.size();
        detail::emit8(code, 0xB8); detail::emit32(code, 1); detail::emit8(code, 0xC3);

        // shim_heap_alloc(rcx=heap, rdx=flags, r8=size) -> bootservices->allocatepool(efiloaderdata=2, size, &out)
        std::size_t off_alloc = code.size();
        {
            detail::emit8(code, 0x48); detail::emit8(code, 0x83); detail::emit8(code, 0xEC); detail::emit8(code, 0x38); // shadow + [rsp+0x28]=out
            detail::emit8(code, 0x48); detail::emit8(code, 0xC7); detail::emit8(code, 0x44); detail::emit8(code, 0x24); detail::emit8(code, 0x28); detail::emit32(code, 0);
            emit_rip_load_rax(code, data_rva + DATA_SYSTEM_TABLE_OFF);
            detail::emit8(code, 0x48); detail::emit8(code, 0x8B); detail::emit8(code, 0x40); detail::emit8(code, 0x60); // rax = bootservices
            detail::emit8(code, 0xB9); detail::emit32(code, 2); // rcx = efiloaderdata (2)
            detail::emit8(code, 0x4C); detail::emit8(code, 0x89); detail::emit8(code, 0xC2); // rdx = size (r8)
            detail::emit8(code, 0x4C); detail::emit8(code, 0x8D); detail::emit8(code, 0x44); detail::emit8(code, 0x24); detail::emit8(code, 0x28); // r8 = &out
            detail::emit8(code, 0xFF); detail::emit8(code, 0x50); detail::emit8(code, 0x40); // call [rax+0x40] (allocatepool)
            detail::emit8(code, 0x48); detail::emit8(code, 0x8B); detail::emit8(code, 0x44); detail::emit8(code, 0x24); detail::emit8(code, 0x28); // rax = out
            detail::emit8(code, 0x48); detail::emit8(code, 0x83); detail::emit8(code, 0xC4); detail::emit8(code, 0x38);
            detail::emit8(code, 0xC3);
        }

        // shim_heap_free(rcx=heap, rdx=flags, r8=ptr) -> bootservices->freepool(ptr)
        std::size_t off_free = code.size();
        {
            detail::emit8(code, 0x48); detail::emit8(code, 0x83); detail::emit8(code, 0xEC); detail::emit8(code, 0x28);
            emit_rip_load_rax(code, data_rva + DATA_SYSTEM_TABLE_OFF);
            detail::emit8(code, 0x48); detail::emit8(code, 0x8B); detail::emit8(code, 0x40); detail::emit8(code, 0x60);
            detail::emit8(code, 0x4C); detail::emit8(code, 0x89); detail::emit8(code, 0xC1); // rcx = ptr (r8)
            detail::emit8(code, 0xFF); detail::emit8(code, 0x50); detail::emit8(code, 0x48); // call [rax+0x48] (freepool)
            detail::emit8(code, 0xB8); detail::emit32(code, 1);
            detail::emit8(code, 0x48); detail::emit8(code, 0x83); detail::emit8(code, 0xC4); detail::emit8(code, 0x28);
            detail::emit8(code, 0xC3);
        }

        // shim_sleep(rcx=ms) -> bootservices->stall(ms * 1000)
        std::size_t off_sleep = code.size();
        {
            detail::emit8(code, 0x48); detail::emit8(code, 0x83); detail::emit8(code, 0xEC); detail::emit8(code, 0x28);
            emit_rip_load_rax(code, data_rva + DATA_SYSTEM_TABLE_OFF);
            detail::emit8(code, 0x48); detail::emit8(code, 0x8B); detail::emit8(code, 0x40); detail::emit8(code, 0x60);
            detail::emit8(code, 0x48); detail::emit8(code, 0x69); detail::emit8(code, 0xC9); detail::emit32(code, 1000); // rcx *= 1000
            detail::emit8(code, 0xFF); detail::emit8(code, 0x90); detail::emit32(code, 0xF8); // call [rax+0xf8] (stall)
            detail::emit8(code, 0x48); detail::emit8(code, 0x83); detail::emit8(code, 0xC4); detail::emit8(code, 0x28);
            detail::emit8(code, 0xC3);
        }

        // shim_exit(rcx=code) -> bootservices->exit(imagehandle, code, 0, null)
        std::size_t off_exit = code.size();
        {
            detail::emit8(code, 0x48); detail::emit8(code, 0x83); detail::emit8(code, 0xEC); detail::emit8(code, 0x28);
            detail::emit8(code, 0x48); detail::emit8(code, 0x89); detail::emit8(code, 0xCA); // rdx = code
            emit_rip_load_rax(code, data_rva + DATA_IMAGE_HANDLE_OFF);
            detail::emit8(code, 0x48); detail::emit8(code, 0x89); detail::emit8(code, 0xC1); // rcx = imagehandle
            emit_rip_load_rax(code, data_rva + DATA_SYSTEM_TABLE_OFF);
            detail::emit8(code, 0x48); detail::emit8(code, 0x8B); detail::emit8(code, 0x40); detail::emit8(code, 0x60);
            detail::emit8(code, 0x45); detail::emit8(code, 0x31); detail::emit8(code, 0xC0); // r8 = 0
            detail::emit8(code, 0x45); detail::emit8(code, 0x31); detail::emit8(code, 0xC9); // r9 = null
            detail::emit8(code, 0xFF); detail::emit8(code, 0x90); detail::emit32(code, 0xD8); // call [rax+0xd8] (exit)
            detail::emit8(code, 0x48); detail::emit8(code, 0x83); detail::emit8(code, 0xC4); detail::emit8(code, 0x28);
            detail::emit8(code, 0xC3);
        }

        // patch jmp_to_init -> rt_init body
        {
            std::int32_t rel = detail::checked_rel32(
                static_cast<std::int64_t>(code.size()) - static_cast<std::int64_t>(jmp_to_init + 4), "UEFI rt_init jmp");
            code[jmp_to_init + 0] = static_cast<std::uint8_t>(rel & 0xFF);
            code[jmp_to_init + 1] = static_cast<std::uint8_t>((rel >> 8) & 0xFF);
            code[jmp_to_init + 2] = static_cast<std::uint8_t>((rel >> 16) & 0xFF);
            code[jmp_to_init + 3] = static_cast<std::uint8_t>((rel >> 24) & 0xFF);
        }

        // rt_init: init com1 serial & fill all 32 slots in .data[0..0xff] via rip-relative lea
        detail::emit_serial_init(code);
        // fill all 32 entries with ret0 first via loop
        emit_rip_lea_rax(code, TEXT_RVA + off_ret0);
        // rdx = &data[0]
        {
            std::size_t rip = TEXT_RVA + code.size() + 7;
            std::int32_t disp = detail::checked_rel32(
                static_cast<std::int64_t>(data_rva) - static_cast<std::int64_t>(rip), "UEFI data lea");
            detail::emit8(code, 0x48); detail::emit8(code, 0x8D); detail::emit8(code, 0x15);
            detail::emit32(code, static_cast<std::uint32_t>(disp));
        }
        detail::emit8(code, 0xB9); detail::emit32(code, static_cast<std::uint32_t>(iat_idx::Count));
        std::size_t fill_loop = code.size();
        detail::emit8(code, 0x48); detail::emit8(code, 0x89); detail::emit8(code, 0x02); // mov [rdx], rax
        detail::emit8(code, 0x48); detail::emit8(code, 0x83); detail::emit8(code, 0xC2); detail::emit8(code, 0x08);
        detail::emit8(code, 0xFF); detail::emit8(code, 0xC9);
        detail::emit8(code, 0x75);
        detail::emit8(code, static_cast<std::uint8_t>(detail::checked_rel8(
            static_cast<std::int64_t>(fill_loop) - static_cast<std::int64_t>(code.size() + 1), "UEFI fill")));

        auto set_slot = [&](std::size_t slot_idx, std::size_t fn_off) {
            emit_rip_lea_rax(code, TEXT_RVA + fn_off);
            emit_rip_store_qword(code, data_rva + iat_slot(slot_idx), 0); // rax
        };
        set_slot(iat_idx::GetProcessHeap, off_ret1);
        set_slot(iat_idx::AllocConsole, off_ret1);
        set_slot(iat_idx::SetConsoleTitleA, off_ret1);
        set_slot(iat_idx::HeapAlloc, off_alloc);
        set_slot(iat_idx::HeapFree, off_free);
        set_slot(iat_idx::Sleep, off_sleep);
        set_slot(iat_idx::ExitProcess, off_exit);
        detail::emit8(code, 0xC3);

        if (code.size() > user_code_offset) {
            throw std::overflow_error(std::format("UEFI runtime shims overflowed: {} > {}", code.size(), user_code_offset));
        }
        while (code.size() < user_code_offset) detail::emit8(code, 0xCC);

        code.insert(code.end(), user_code.begin(), user_code.end());
        return code;
    }
};

// legacy bios bootable image generator (.bin, 16-bit mbr -> 32-bit -> 64-bit)
class BiosImageGenerator {
public:
    static constexpr std::size_t SECTOR_SIZE = 512;
    static constexpr std::uint32_t MBR_LOAD_ADDR = 0x7C00;
    static constexpr std::uint32_t STAGE2_LOAD_ADDR = 0x7E00; // right after 512-byte mbr

    static constexpr std::size_t ENTRY_SIZE = startup_layout::UEFI_ENTRY_SIZE;
    static constexpr std::size_t PRINT_OFFSET = startup_layout::UEFI_PRINT_OFFSET;
    static constexpr std::size_t PRINT_SIZE = startup_layout::UEFI_PRINT_SIZE;
    static constexpr std::size_t SET_TITLE_OFFSET = startup_layout::UEFI_SET_TITLE_OFFSET;
    static constexpr std::size_t ALLOC_CONSOLE_OFFSET = startup_layout::UEFI_ALLOC_CONSOLE_OFFSET;
    static constexpr std::size_t PRINT_HEX_OFFSET = startup_layout::UEFI_PRINT_HEX_OFFSET;
    static constexpr std::size_t CRASH_HANDLER_OFFSET = startup_layout::UEFI_CRASH_HANDLER_OFFSET;
    static constexpr std::size_t CRASH_HANDLER_SIZE = 0x60;
    static constexpr std::size_t RT_SHIMS_SIZE = 0x200;

    struct Layout {
        std::size_t rt_shims_offset;
        std::size_t startup_code_size;
    };

    static Layout compute_layout([[maybe_unused]] bool debug_mode = false) {
        Layout layout{};
        layout.rt_shims_offset = detail::align_up(CRASH_HANDLER_OFFSET + CRASH_HANDLER_SIZE, 16);
        layout.startup_code_size = detail::align_up(layout.rt_shims_offset + RT_SHIMS_SIZE, 16);
        return layout;
    }

    std::vector<std::uint8_t> generate(const GenerateConfig& cfg) {
        auto user_code = cfg.code;
        auto layout = compute_layout(cfg.healing_mode != ast::HealingMode::Off);
        std::size_t user_code_offset = layout.startup_code_size;

        // place .data right after stage2 code (16-byte aligned)
        std::size_t stage2_code_end = detail::align_up(user_code_offset + user_code.size(), 16);
        std::size_t data_off = stage2_code_end; // offset within stage2

        // patch iat fixups in user_code -> rip-relative into data_off + iat_offset
        for (const auto& fixup : cfg.iat_fixups) {
            if (fixup.patch_site + 4 > user_code.size()) {
                throw std::logic_error("BIOS IAT fixup extends past user code");
            }
            std::size_t iat_off = data_off + fixup.iat_offset;
            std::size_t code_off = user_code_offset + fixup.patch_site + 4;
            std::int32_t disp = detail::checked_rel32(
                static_cast<std::int64_t>(iat_off) - static_cast<std::int64_t>(code_off),
                "BIOS IAT fixup");
            user_code[fixup.patch_site + 0] = static_cast<std::uint8_t>(disp & 0xFF);
            user_code[fixup.patch_site + 1] = static_cast<std::uint8_t>((disp >> 8) & 0xFF);
            user_code[fixup.patch_site + 2] = static_cast<std::uint8_t>((disp >> 16) & 0xFF);
            user_code[fixup.patch_site + 3] = static_cast<std::uint8_t>((disp >> 24) & 0xFF);
        }

        auto stage2 = build_stage2(user_code, cfg.main_offset, data_off, layout);
        // append .data (256-byte runtime table + 16-byte heap cursor + 16-byte vga cursor)
        std::size_t stage2_total = detail::align_up(data_off + 0x140, SECTOR_SIZE);
        detail::pad_to(stage2, stage2_total);

        std::size_t stage2_sectors = stage2_total / SECTOR_SIZE;
        if (stage2_sectors > 1024) {
            throw std::overflow_error("BIOS image exceeds low-memory loader limit (1024 sectors / 512 KiB)");
        }

        auto mbr = build_mbr(static_cast<std::uint16_t>(stage2_sectors));
        std::vector<std::uint8_t> img;
        img.reserve(SECTOR_SIZE + stage2.size());
        img.insert(img.end(), mbr.begin(), mbr.end());
        img.insert(img.end(), stage2.begin(), stage2.end());
        return img;
    }

    static std::vector<std::string> validate_bios(const std::vector<std::uint8_t>& img) {
        std::vector<std::string> errors;
        if (img.size() < SECTOR_SIZE || (img.size() % SECTOR_SIZE) != 0) {
            errors.push_back("BIOS image size must be a non-zero multiple of 512 bytes");
            return errors;
        }
        if (img[510] != 0x55 || img[511] != 0xAA) {
            errors.push_back("BIOS MBR missing 0x55AA boot signature");
        }
        return errors;
    }

private:
    // 512-byte 16-bit real mode -> 32-bit protected mode -> 64-bit long mode mbr bootloader
    static std::vector<std::uint8_t> build_mbr(std::uint16_t stage2_sectors) {
        std::vector<std::uint8_t> b;
        b.reserve(SECTOR_SIZE);
        auto e8 = [&](std::uint8_t v) { b.push_back(v); };
        auto e16 = [&](std::uint16_t v) { detail::emit16(b, v); };
        auto e32 = [&](std::uint32_t v) { detail::emit32(b, v); };

        // 16-bit real mode entry at 0x7c00:
        e8(0xFA);                         // cli
        e8(0x31); e8(0xC0);               // xor ax, ax
        e8(0x8E); e8(0xD8);               // mov ds, ax
        e8(0x8E); e8(0xC0);               // mov es, ax
        e8(0x8E); e8(0xD0);               // mov ss, ax
        e8(0xBC); e16(0x7C00);            // mov sp, 0x7c00

        // load stage2 in 32-sector (16 KiB) chunks via int 13h ah=42h so we never wrap a 64 KiB segment
        // bp = remaining sectors, si = dap_addr (starts at seg 0x07E0:0000 = 0x7E00, lba 1)
        e8(0xBD); e16(stage2_sectors);    // mov bp, stage2_sectors
        e8(0xBE); std::size_t dap_ref = b.size(); e16(0); // mov si, dap_addr
        std::size_t lba_loop = b.size();
        e8(0x89); e8(0xE8);               // mov ax, bp
        e8(0x3D); e16(32);                // cmp ax, 32
        e8(0x76); e8(3);                  // jbe +3
        e8(0xB8); e16(32);                // mov ax, 32
        e8(0x89); e8(0x44); e8(0x02);     // mov [si+2], ax (dap.count)
        e8(0x50);                         // push ax (save chunk count)
        e8(0xB4); e8(0x42);               // mov ah, 0x42
        e8(0xCD); e8(0x13);               // int 0x13
        e8(0x58);                         // pop ax
        e8(0x72); std::size_t jc_chs_fallback = b.size(); e8(0); // jc chs_fallback
        e8(0x29); e8(0xC5);               // sub bp, ax
        e8(0x74); std::size_t jz_load_done = b.size(); e8(0); // jz load_done
        e8(0x01); e8(0x44); e8(0x08);     // add [si+8], ax (dap.lba_lo += chunk)
        e8(0x81); e8(0x44); e8(0x06); e16(0x0400); // add word [si+6], 0x0400 (dap.seg += 16 KiB)
        e8(0xEB); e8(static_cast<std::uint8_t>(static_cast<int>(lba_loop) - static_cast<int>(b.size() + 1)));

        // fallback to chs int 13h ah=02h (for tiny floppy images where ah=42h isn't supported)
        b[jc_chs_fallback] = static_cast<std::uint8_t>(b.size() - (jc_chs_fallback + 1));
        e8(0xB4); e8(0x02);               // mov ah, 0x02
        e8(0xB0); e8(static_cast<std::uint8_t>(stage2_sectors > 64 ? 64 : stage2_sectors));
        e8(0xB5); e8(0x00);               // mov ch, 0 (cyl 0)
        e8(0xB1); e8(0x02);               // mov cl, 2 (sector 2)
        e8(0xB6); e8(0x00);               // mov dh, 0 (head 0)
        e8(0xBB); e16(0x7E00);            // mov bx, 0x7e00
        e8(0xCD); e8(0x13);               // int 0x13
        b[jz_load_done] = static_cast<std::uint8_t>(b.size() - (jz_load_done + 1));

        // enable fast a20 (port 0x92)
        e8(0xE4); e8(0x92);               // in al, 0x92
        e8(0x0C); e8(0x02);               // or al, 2
        e8(0xE6); e8(0x92);               // out 0x92, al

        // zero 6 pages at 0x1000..0x6fff (pml4=0x1000, pdpt=0x2000, pd0..pd3=0x3000..0x6fff -> 4 GiB)
        e8(0xBF); e16(0x1000);            // mov di, 0x1000
        e8(0xB9); e16(0x3000);            // mov cx, 0x3000 (12288 words = 24kb)
        e8(0x31); e8(0xC0);               // xor ax, ax
        e8(0xF3); e8(0xAB);               // rep stosw

        // pml4[0] = 0x2003 (present | rw)
        e8(0xC7); e8(0x06); e16(0x1000); e16(0x2003);
        // pdpt[0..3] = 0x3003, 0x4003, 0x5003, 0x6003 (identity-map full 4 GiB incl. PCI/VGA LFB)
        e8(0xC7); e8(0x06); e16(0x2000); e16(0x3003);
        e8(0xC7); e8(0x06); e16(0x2008); e16(0x4003);
        e8(0xC7); e8(0x06); e16(0x2010); e16(0x5003);
        e8(0xC7); e8(0x06); e16(0x2018); e16(0x6003);
        // fill pd0..pd3[0..2047] with 2mb identity huge pages (0x00000083 + i * 0x200000) -> 4 gib
        e8(0xBF); e16(0x3000);            // mov di, 0x3000
        e8(0x66); e8(0xB8); e32(0x00000083); // mov eax, 0x83 (p|rw|ps)
        e8(0xB9); e16(2048);              // mov cx, 2048
        std::size_t pd_loop = b.size();
        e8(0x66); e8(0x89); e8(0x05);     // mov [di], eax
        e8(0x66); e8(0x05); e32(0x00200000); // add eax, 2mb
        e8(0x83); e8(0xC7); e8(0x08);     // add di, 8
        e8(0xE2); e8(static_cast<std::uint8_t>(static_cast<int>(pd_loop) - static_cast<int>(b.size() + 1))); // loop pd_loop

        // enable pae + osfxsr + osxmmexcpt (cr4 |= 0x620) so sse/xmm works in 64-bit mode
        e8(0x0F); e8(0x20); e8(0xE0);     // mov eax, cr4
        e8(0x66); e8(0x0D); e32(0x00000620); // or eax, 0x620
        e8(0x0F); e8(0x22); e8(0xE0);     // mov cr4, eax

        // load cr3 = 0x1000
        e8(0x66); e8(0xB8); e32(0x1000);  // mov eax, 0x1000
        e8(0x0F); e8(0x22); e8(0xD8);     // mov cr3, eax

        // enable long mode in ia32_efer (msr 0xc0000080, bit 8 = lme)
        e8(0x66); e8(0xB9); e32(0xC0000080); // mov ecx, 0xc0000080
        e8(0x0F); e8(0x32);               // rdmsr
        e8(0x66); e8(0x0D); e32(0x00000100); // or eax, 0x100
        e8(0x0F); e8(0x30);               // wrmsr

        // load gdt
        e8(0x0F); e8(0x01); e8(0x16); std::size_t gdtr_ref = b.size(); e16(0); // lgdt [gdtr]

        // enable protected mode + paging + mp, clear em (cr0 = (cr0 & ~4) | 0x80000003)
        e8(0x0F); e8(0x20); e8(0xC0);     // mov eax, cr0
        e8(0x66); e8(0x83); e8(0xE0); e8(0xFB); // and eax, ~4 (clear em)
        e8(0x66); e8(0x0D); e32(0x80000003); // or eax, 0x80000003 (pe|mp|pg)
        e8(0x0F); e8(0x22); e8(0xC0);     // mov cr0, eax

        // far jump directly into 64-bit long mode at selector 0x08 : 0x7e00!
        // ea <off16> <sel16>
        e8(0xEA); e16(0x7E00); e16(0x0008);

        // align to 8 bytes for gdt & dap
        while (b.size() % 8 != 0) e8(0x00);

        // gdt (3 entries: 0x00 null, 0x08 64-bit code, 0x10 data)
        std::size_t gdt_off = b.size();
        e32(0x00000000); e32(0x00000000); // 0x00: null
        e32(0x00000000); e32(0x00209A00); // 0x08: 64-bit code (l=1, p=1, dpl=0, s=1, type=0xa)
        e32(0x00000000); e32(0x00009200); // 0x10: data (p=1, s=1, type=0x2)

        std::size_t gdtr_off = b.size();
        e16(23);                          // limit = 3*8 - 1
        e32(MBR_LOAD_ADDR + static_cast<std::uint32_t>(gdt_off)); // base

        // patch gdtr_ref
        std::uint16_t gdtr_addr = static_cast<std::uint16_t>(MBR_LOAD_ADDR + gdtr_off);
        b[gdtr_ref + 0] = static_cast<std::uint8_t>(gdtr_addr & 0xFF);
        b[gdtr_ref + 1] = static_cast<std::uint8_t>((gdtr_addr >> 8) & 0xFF);

        // disk address packet (16 bytes) for int 13h ah=42h
        std::size_t dap_off = b.size();
        e8(16); e8(0);                    // size=16, reserved=0
        e16(32);                          // sectors per chunk (patched in loop)
        e16(0x0000); e16(0x07E0);         // dest buffer 07E0:0000 (= physical 0x7E00)
        e32(1); e32(0);                   // starting lba = 1 (sector right after mbr)

        std::uint16_t dap_addr = static_cast<std::uint16_t>(MBR_LOAD_ADDR + dap_off);
        b[dap_ref + 0] = static_cast<std::uint8_t>(dap_addr & 0xFF);
        b[dap_ref + 1] = static_cast<std::uint8_t>((dap_addr >> 8) & 0xFF);

        if (b.size() > 510) {
            throw std::overflow_error("BIOS MBR exceeded 510 bytes");
        }
        detail::pad_to(b, 510);
        e8(0x55); e8(0xAA);
        return b;
    }

    // 64-bit long mode stage2 at physical 0x7e00
    std::vector<std::uint8_t> build_stage2(
        const std::vector<std::uint8_t>& user_code,
        std::size_t main_offset,
        std::size_t data_off,
        const Layout& layout
    ) {
        std::vector<std::uint8_t> code;
        std::size_t user_code_offset = layout.startup_code_size;
        std::size_t heap_cur_off = data_off + 0x100;
        std::size_t vga_pos_off = data_off + 0x108;

        // 64-bit entry at 0x7e00 (offset 0)
        // reload data segments (0x10) and set 64-bit stack at 0x90000
        detail::emit8(code, 0x66); detail::emit8(code, 0xB8); detail::emit16(code, 0x0010); // mov ax, 0x10
        detail::emit8(code, 0x8E); detail::emit8(code, 0xD8); // mov ds, ax
        detail::emit8(code, 0x8E); detail::emit8(code, 0xC0); // mov es, ax
        detail::emit8(code, 0x8E); detail::emit8(code, 0xD0); // mov ss, ax
        detail::emit8(code, 0x48); detail::emit8(code, 0xC7); detail::emit8(code, 0xC4); detail::emit32(code, 0x90000); // mov rsp, 0x90000
        detail::emit8(code, 0x48); detail::emit8(code, 0x83); detail::emit8(code, 0xEC); detail::emit8(code, 0x20); // shadow space

        // init com1 + runtime pointer table + bump heap
        detail::emit_call_local(code, layout.rt_shims_offset, "BIOS rt_init");

        // call user main()
        detail::emit_call_local(code, user_code_offset + main_offset, "BIOS main");

        // clean halt (also pulse qemu acpi/shutdown & isa-debug-exit ports if present)
        // out 0x604, 0x2000 (qemu acpi poweroff)
        detail::emit8(code, 0x66); detail::emit8(code, 0xBA); detail::emit16(code, 0x0604);
        detail::emit8(code, 0x66); detail::emit8(code, 0xB8); detail::emit16(code, 0x2000);
        detail::emit8(code, 0x66); detail::emit8(code, 0xEF); // out dx, ax
        // halt loop
        detail::emit8(code, 0xFA); // cli
        detail::emit8(code, 0xF4); // hlt
        detail::emit8(code, 0xEB); detail::emit8(code, 0xFC); // jmp $-2

        if (code.size() > ENTRY_SIZE) throw std::overflow_error("BIOS 64-bit entry overflow");
        while (code.size() < PRINT_OFFSET) detail::emit8(code, 0xCC);

        // print_impl(const char* rcx): writes to com1 (0x3f8) and vga text buffer (0xb8000)
        std::size_t print_start = code.size();
        {
            detail::emit8(code, 0x53); // push rbx
            detail::emit8(code, 0x48); detail::emit8(code, 0x89); detail::emit8(code, 0xCB); // rbx = str
            detail::emit8(code, 0x48); detail::emit8(code, 0x85); detail::emit8(code, 0xDB);
            detail::emit8(code, 0x74); std::size_t jz_null = code.size(); detail::emit8(code, 0);

            std::size_t loop = code.size();
            detail::emit8(code, 0x0F); detail::emit8(code, 0xB6); detail::emit8(code, 0x03); // al = [rbx]
            detail::emit8(code, 0x84); detail::emit8(code, 0xC0);
            detail::emit8(code, 0x74); std::size_t jz_end = code.size(); detail::emit8(code, 0);

            // if '\n', send '\r' first to com1
            detail::emit8(code, 0x3C); detail::emit8(code, '\n');
            detail::emit8(code, 0x75); std::size_t not_nl = code.size(); detail::emit8(code, 0);
            detail::emit8(code, 0xB0); detail::emit8(code, '\r');
            detail::emit_serial_putc_al(code);
            detail::emit8(code, 0xB0); detail::emit8(code, '\n');
            detail::patch8(code, not_nl, "bios not nl");

            detail::emit_serial_putc_al(code);

            // also write printable char to vga text memory 0xb8000
            detail::emit8(code, 0x3C); detail::emit8(code, 0x20);
            detail::emit8(code, 0x72); std::size_t skip_vga = code.size(); detail::emit8(code, 0);
            {
                std::size_t rip = code.size() + 7;
                std::int32_t disp = detail::checked_rel32(
                    static_cast<std::int64_t>(vga_pos_off) - static_cast<std::int64_t>(rip), "bios vga load");
                detail::emit8(code, 0x48); detail::emit8(code, 0x8B); detail::emit8(code, 0x0D);
                detail::emit32(code, static_cast<std::uint32_t>(disp)); // mov rcx, [rip+vga_pos]
            }
            detail::emit8(code, 0x80); detail::emit8(code, 0xCC); detail::emit8(code, 0x0F); // mov ah, 0x0f (white on black)
            // mov r8d, 0xb8000; mov [r8+rcx*2], ax
            detail::emit8(code, 0x41); detail::emit8(code, 0xB8); detail::emit32(code, 0xB8000); // mov r8d, 0xb8000
            detail::emit8(code, 0x66); detail::emit8(code, 0x41); detail::emit8(code, 0x89); detail::emit8(code, 0x04); detail::emit8(code, 0x48); // mov [r8+rcx*2], ax
            detail::emit8(code, 0x48); detail::emit8(code, 0xFF); detail::emit8(code, 0xC1); // inc rcx
            {
                std::size_t rip = code.size() + 7;
                std::int32_t disp = detail::checked_rel32(
                    static_cast<std::int64_t>(vga_pos_off) - static_cast<std::int64_t>(rip), "bios vga store");
                detail::emit8(code, 0x48); detail::emit8(code, 0x89); detail::emit8(code, 0x0D);
                detail::emit32(code, static_cast<std::uint32_t>(disp)); // mov [rip+vga_pos], rcx
            }
            detail::patch8(code, skip_vga, "bios skip vga");

            detail::emit8(code, 0x48); detail::emit8(code, 0xFF); detail::emit8(code, 0xC3); // inc rbx
            detail::emit8(code, 0xEB);
            detail::emit8(code, static_cast<std::uint8_t>(detail::checked_rel8(
                static_cast<std::int64_t>(loop) - static_cast<std::int64_t>(code.size() + 1), "bios print loop")));
            detail::patch8(code, jz_null, "bios print null");
            detail::patch8(code, jz_end, "bios print end");
            detail::emit8(code, 0x5B);
            detail::emit8(code, 0xC3);
        }
        if (code.size() - print_start > PRINT_SIZE) throw std::overflow_error("BIOS print_impl overflow");
        while (code.size() < SET_TITLE_OFFSET) detail::emit8(code, 0xCC);
        detail::emit8(code, 0xC3);
        while (code.size() < ALLOC_CONSOLE_OFFSET) detail::emit8(code, 0xCC);
        detail::emit8(code, 0xB8); detail::emit32(code, 1); detail::emit8(code, 0xC3);
        while (code.size() < PRINT_HEX_OFFSET) detail::emit8(code, 0xCC);
        detail::build_freestanding_print_hex(code, PRINT_OFFSET);
        while (code.size() < CRASH_HANDLER_OFFSET) detail::emit8(code, 0xCC);
        detail::emit8(code, 0xFA); detail::emit8(code, 0xF4); detail::emit8(code, 0xEB); detail::emit8(code, 0xFC);
        while (code.size() < layout.rt_shims_offset) detail::emit8(code, 0xCC);

        // bios runtime shims + rt_init
        detail::emit8(code, 0xE9); std::size_t jmp_to_init = code.size(); detail::emit32(code, 0);

        std::size_t off_ret0 = code.size();
        detail::emit8(code, 0x31); detail::emit8(code, 0xC0); detail::emit8(code, 0xC3);

        std::size_t off_ret1 = code.size();
        detail::emit8(code, 0xB8); detail::emit32(code, 1); detail::emit8(code, 0xC3);

        // bump allocator starting at 0x200000 (2mb mark)
        std::size_t off_alloc = code.size();
        {
            // r8 = size -> align to 16
            detail::emit8(code, 0x49); detail::emit8(code, 0x83); detail::emit8(code, 0xC0); detail::emit8(code, 0x0F);
            detail::emit8(code, 0x49); detail::emit8(code, 0x83); detail::emit8(code, 0xE0); detail::emit8(code, 0xF0);
            std::size_t rip1 = code.size() + 7;
            std::int32_t d1 = detail::checked_rel32(static_cast<std::int64_t>(heap_cur_off) - static_cast<std::int64_t>(rip1), "bios heap load");
            detail::emit8(code, 0x48); detail::emit8(code, 0x8B); detail::emit8(code, 0x05); detail::emit32(code, static_cast<std::uint32_t>(d1));
            detail::emit8(code, 0x49); detail::emit8(code, 0x01); detail::emit8(code, 0xC0); // add r8, rax
            std::size_t rip2 = code.size() + 7;
            std::int32_t d2 = detail::checked_rel32(static_cast<std::int64_t>(heap_cur_off) - static_cast<std::int64_t>(rip2), "bios heap store");
            detail::emit8(code, 0x4C); detail::emit8(code, 0x89); detail::emit8(code, 0x05); detail::emit32(code, static_cast<std::uint32_t>(d2));
            detail::emit8(code, 0xC3);
        }

        // exitprocess: acpi shutdown + halt
        std::size_t off_exit = code.size();
        detail::emit8(code, 0x66); detail::emit8(code, 0xBA); detail::emit16(code, 0x0604);
        detail::emit8(code, 0x66); detail::emit8(code, 0xB8); detail::emit16(code, 0x2000);
        detail::emit8(code, 0x66); detail::emit8(code, 0xEF);
        detail::emit8(code, 0xFA); detail::emit8(code, 0xF4); detail::emit8(code, 0xEB); detail::emit8(code, 0xFC);

        {
            std::int32_t rel = detail::checked_rel32(
                static_cast<std::int64_t>(code.size()) - static_cast<std::int64_t>(jmp_to_init + 4), "BIOS rt_init jmp");
            code[jmp_to_init + 0] = static_cast<std::uint8_t>(rel & 0xFF);
            code[jmp_to_init + 1] = static_cast<std::uint8_t>((rel >> 8) & 0xFF);
            code[jmp_to_init + 2] = static_cast<std::uint8_t>((rel >> 16) & 0xFF);
            code[jmp_to_init + 3] = static_cast<std::uint8_t>((rel >> 24) & 0xFF);
        }

        // rt_init: init com1, init bump heap = 0x200000, populate 32-entry table
        detail::emit_serial_init(code);
        detail::emit8(code, 0x48); detail::emit8(code, 0xC7); detail::emit8(code, 0xC0); detail::emit32(code, 0x200000);
        {
            std::size_t rip = code.size() + 7;
            std::int32_t disp = detail::checked_rel32(static_cast<std::int64_t>(heap_cur_off) - static_cast<std::int64_t>(rip), "bios heap init");
            detail::emit8(code, 0x48); detail::emit8(code, 0x89); detail::emit8(code, 0x05); detail::emit32(code, static_cast<std::uint32_t>(disp));
        }

        auto lea_rax = [&](std::size_t off) {
            std::size_t rip = code.size() + 7;
            std::int32_t disp = detail::checked_rel32(static_cast<std::int64_t>(off) - static_cast<std::int64_t>(rip), "bios lea");
            detail::emit8(code, 0x48); detail::emit8(code, 0x8D); detail::emit8(code, 0x05); detail::emit32(code, static_cast<std::uint32_t>(disp));
        };
        auto set_slot = [&](std::size_t slot_idx, std::size_t fn_off) {
            lea_rax(fn_off);
            std::size_t rip = code.size() + 7;
            std::int32_t disp = detail::checked_rel32(
                static_cast<std::int64_t>(data_off + iat_slot(slot_idx)) - static_cast<std::int64_t>(rip), "bios slot");
            detail::emit8(code, 0x48); detail::emit8(code, 0x89); detail::emit8(code, 0x05); detail::emit32(code, static_cast<std::uint32_t>(disp));
        };

        // fill all 32 slots with ret0
        lea_rax(off_ret0);
        {
            std::size_t rip = code.size() + 7;
            std::int32_t disp = detail::checked_rel32(static_cast<std::int64_t>(data_off) - static_cast<std::int64_t>(rip), "bios table");
            detail::emit8(code, 0x48); detail::emit8(code, 0x8D); detail::emit8(code, 0x15); detail::emit32(code, static_cast<std::uint32_t>(disp));
        }
        detail::emit8(code, 0xB9); detail::emit32(code, static_cast<std::uint32_t>(iat_idx::Count));
        std::size_t fl = code.size();
        detail::emit8(code, 0x48); detail::emit8(code, 0x89); detail::emit8(code, 0x02);
        detail::emit8(code, 0x48); detail::emit8(code, 0x83); detail::emit8(code, 0xC2); detail::emit8(code, 0x08);
        detail::emit8(code, 0xFF); detail::emit8(code, 0xC9);
        detail::emit8(code, 0x75);
        detail::emit8(code, static_cast<std::uint8_t>(detail::checked_rel8(
            static_cast<std::int64_t>(fl) - static_cast<std::int64_t>(code.size() + 1), "bios fill")));

        set_slot(iat_idx::GetProcessHeap, off_ret1);
        set_slot(iat_idx::AllocConsole, off_ret1);
        set_slot(iat_idx::SetConsoleTitleA, off_ret1);
        set_slot(iat_idx::HeapAlloc, off_alloc);
        set_slot(iat_idx::HeapFree, off_ret1);
        set_slot(iat_idx::ExitProcess, off_exit);
        detail::emit8(code, 0xC3);

        if (code.size() > user_code_offset) throw std::overflow_error("BIOS shims overflow");
        while (code.size() < user_code_offset) detail::emit8(code, 0xCC);
        code.insert(code.end(), user_code.begin(), user_code.end());
        return code;
    }
};

} // namespace sable::uefi

#endif // sable_backend_uefi
