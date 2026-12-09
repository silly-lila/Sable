// elf - native Linux x86-64 ELF64 executable generator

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
#include <cstring>
#include <cstdint>
#include <cassert>
#include <limits>

export module sable.elf;

import sable.ast;
import sable.types;
import std;

#if SABLE_BACKEND_LINUX

export namespace sable::elf {

using sable::iat_slot;
namespace iat_idx = sable::iat_idx;
namespace iat = sable::iat;
using sable::IatFixup;
using sable::LineMapEntry;

// ELF64 binary structures (portable across Windows & Linux hosts)
#pragma pack(push, 1)
struct Elf64_Ehdr {
    std::uint8_t  e_ident[16];
    std::uint16_t e_type;
    std::uint16_t e_machine;
    std::uint32_t e_version;
    std::uint64_t e_entry;
    std::uint64_t e_phoff;
    std::uint64_t e_shoff;
    std::uint32_t e_flags;
    std::uint16_t e_ehsize;
    std::uint16_t e_phentsize;
    std::uint16_t e_phnum;
    std::uint16_t e_shentsize;
    std::uint16_t e_shnum;
    std::uint16_t e_shstrndx;
};

struct Elf64_Phdr {
    std::uint32_t p_type;
    std::uint32_t p_flags;
    std::uint64_t p_offset;
    std::uint64_t p_vaddr;
    std::uint64_t p_paddr;
    std::uint64_t p_filesz;
    std::uint64_t p_memsz;
    std::uint64_t p_align;
};
#pragma pack(pop)

static_assert(sizeof(Elf64_Ehdr) == 64);
static_assert(sizeof(Elf64_Phdr) == 56);

constexpr std::uint16_t ET_EXEC = 2;
constexpr std::uint16_t EM_X86_64 = 62;
constexpr std::uint32_t PT_LOAD = 1;
constexpr std::uint32_t PF_X = 1;
constexpr std::uint32_t PF_W = 2;
constexpr std::uint32_t PF_R = 4;

struct GenerateConfig {
    std::vector<std::uint8_t> code;
    std::size_t main_offset = 0;
    std::vector<IatFixup> iat_fixups;
    std::string debug_source;
    std::vector<LineMapEntry> line_map;
    ast::HealingMode healing_mode = ast::HealingMode::Off;
    bool writable_text = false;
};

class ElfImageGenerator {
public:
    static constexpr std::uint64_t IMAGE_BASE = 0x400000ULL;
    static constexpr std::size_t PAGE_ALIGN = 0x1000;
    static constexpr std::size_t TEXT_RVA = 0x1000;

    // Startup routine slots match startup_layout::EXE_* so codegen stays uniform
    static constexpr std::size_t ENTRY_SIZE = startup_layout::EXE_ENTRY_SIZE;
    static constexpr std::size_t PRINT_OFFSET = startup_layout::EXE_PRINT_OFFSET;
    static constexpr std::size_t PRINT_SIZE = startup_layout::PRINT_SIZE;
    static constexpr std::size_t SET_TITLE_OFFSET = startup_layout::EXE_SET_TITLE_OFFSET;
    static constexpr std::size_t SET_TITLE_SIZE = startup_layout::SET_TITLE_SIZE;
    static constexpr std::size_t ALLOC_CONSOLE_OFFSET = startup_layout::EXE_ALLOC_CONSOLE_OFFSET;
    static constexpr std::size_t ALLOC_CONSOLE_SIZE = startup_layout::ALLOC_CONSOLE_SIZE;
    static constexpr std::size_t PRINT_HEX_OFFSET = startup_layout::EXE_PRINT_HEX_OFFSET;
    static constexpr std::size_t PRINT_HEX_SIZE = startup_layout::PRINT_HEX_SIZE;
    static constexpr std::size_t CRASH_HANDLER_OFFSET = startup_layout::EXE_CRASH_HANDLER_OFFSET;

    static constexpr std::size_t CRASH_HANDLER_SIZE_DEBUG = 0x1000;
    static constexpr std::size_t CRASH_HANDLER_SIZE_RELEASE = 0x100;
    static constexpr std::size_t RT_SHIMS_SIZE = 0xE00;

    // .data layout:
    // [0x000..0x0FF] 32 x 8-byte function pointers (Linux runtime shims)
    // [0x100..0x11F] heap allocator state (lock, cur, end, reserved)
    // [0x120..0x19F] 16-bucket power-of-two segregated free-list heads (32B..1MB)
    // [0x1A0..0x1AF] crash handler state (freeze latch, active flag)
    static constexpr std::size_t IAT_TABLE_SIZE = iat_idx::Count * 8;
    static constexpr std::size_t HEAP_STATE_OFFSET = 0x100;
    static constexpr std::size_t CRASH_STATE_OFFSET = 0x1A0;
    static constexpr std::size_t DATA_BASE_SIZE = 0x200;

    struct Layout {
        std::size_t crash_handler_size;
        std::size_t rt_shims_offset;
        std::size_t rt_shims_size;
        std::size_t startup_code_size;
    };

    static Layout compute_layout(bool debug_mode) {
        Layout layout{};
        layout.crash_handler_size = debug_mode ? CRASH_HANDLER_SIZE_DEBUG : CRASH_HANDLER_SIZE_RELEASE;
        layout.rt_shims_offset = align_up(CRASH_HANDLER_OFFSET + layout.crash_handler_size, 16);
        layout.rt_shims_size = RT_SHIMS_SIZE;
        layout.startup_code_size = align_up(layout.rt_shims_offset + layout.rt_shims_size, 16);
        return layout;
    }

    std::vector<std::uint8_t> generate(const GenerateConfig& cfg) {
        auto user_code = cfg.code;
        bool has_debug = !cfg.debug_source.empty();
        bool has_linemap = has_debug && !cfg.line_map.empty();
        bool debug_mode = cfg.healing_mode != ast::HealingMode::Off;

        auto layout = compute_layout(debug_mode);
        std::size_t user_code_offset = layout.startup_code_size;

        std::size_t estimated_text_size = user_code_offset + user_code.size();
        if (estimated_text_size > static_cast<std::size_t>((std::numeric_limits<std::int32_t>::max)())) {
            throw std::overflow_error("ELF startup + user code exceeds rel32-safe range");
        }
        std::size_t text_pages = (estimated_text_size + PAGE_ALIGN - 1) / PAGE_ALIGN;
        std::size_t data_rva = TEXT_RVA + text_pages * PAGE_ALIGN;

        const std::size_t src_size = has_debug ? cfg.debug_source.size() + 1 : 0;
        const std::size_t srcmap_size = has_linemap ? (cfg.line_map.size() * 8 + 4) : 0;
        std::size_t src_rva = has_debug ? (data_rva + PAGE_ALIGN) : 0;
        std::size_t srcmap_rva = has_linemap ? (src_rva + align_up(src_size, PAGE_ALIGN)) : 0;

        // Patch IAT fixups in user_code to point into .data[iat_offset]
        for (const auto& fixup : cfg.iat_fixups) {
            if (fixup.patch_site + 4 > user_code.size()) {
                throw std::logic_error("ELF IAT fixup patch site extends past generated user code");
            }
            std::size_t iat_rva = data_rva + fixup.iat_offset;
            std::size_t code_rva = TEXT_RVA + user_code_offset + fixup.patch_site + 4;
            std::int32_t disp = checked_rel32(
                static_cast<std::int64_t>(iat_rva) - static_cast<std::int64_t>(code_rva),
                "ELF IAT fixup");
            user_code[fixup.patch_site + 0] = static_cast<std::uint8_t>(disp & 0xFF);
            user_code[fixup.patch_site + 1] = static_cast<std::uint8_t>((disp >> 8) & 0xFF);
            user_code[fixup.patch_site + 2] = static_cast<std::uint8_t>((disp >> 16) & 0xFF);
            user_code[fixup.patch_site + 3] = static_cast<std::uint8_t>((disp >> 24) & 0xFF);
        }

        // Build .text (entry + print + print_hex + crash handler + Linux runtime shims + user_code)
        std::array<std::uint64_t, iat_idx::Count> shim_addrs{};
        auto text = build_code(
            user_code,
            cfg.main_offset,
            data_rva,
            srcmap_rva,
            src_rva,
            cfg.healing_mode,
            layout,
            shim_addrs
        );

        std::size_t text_file_sz = align_up(text.size(), PAGE_ALIGN);
        // Re-verify text did not grow beyond planned page count
        if (text_file_sz > text_pages * PAGE_ALIGN) {
            throw std::overflow_error("ELF .text exceeded planned page allocation");
        }

        // Build .data (32 x 8-byte shim pointer table + zeroed runtime state)
        std::vector<std::uint8_t> data(DATA_BASE_SIZE, 0);
        for (std::size_t i = 0; i < iat_idx::Count; ++i) {
            std::uint64_t addr = shim_addrs[i];
            std::memcpy(data.data() + i * 8, &addr, 8);
        }
        std::size_t data_file_sz = align_up(data.size(), PAGE_ALIGN);
        std::size_t src_file_sz = has_debug ? align_up(src_size, PAGE_ALIGN) : 0;
        std::size_t srcmap_file_sz = has_linemap ? align_up(srcmap_size, PAGE_ALIGN) : 0;

        // Program headers: .text, .data, optional .src, optional .srcmap
        std::vector<Elf64_Phdr> phdrs;
        std::size_t text_file_off = PAGE_ALIGN;
        std::size_t data_file_off = text_file_off + text_file_sz;
        std::size_t src_file_off = data_file_off + data_file_sz;
        std::size_t srcmap_file_off = src_file_off + src_file_sz;

        {
            Elf64_Phdr ph{};
            ph.p_type = PT_LOAD;
            ph.p_flags = PF_R | PF_X | (cfg.writable_text ? PF_W : 0);
            ph.p_offset = text_file_off;
            ph.p_vaddr = IMAGE_BASE + TEXT_RVA;
            ph.p_paddr = ph.p_vaddr;
            ph.p_filesz = text.size();
            ph.p_memsz = text.size();
            ph.p_align = PAGE_ALIGN;
            phdrs.push_back(ph);
        }
        {
            Elf64_Phdr ph{};
            ph.p_type = PT_LOAD;
            ph.p_flags = PF_R | PF_W;
            ph.p_offset = data_file_off;
            ph.p_vaddr = IMAGE_BASE + data_rva;
            ph.p_paddr = ph.p_vaddr;
            ph.p_filesz = data.size();
            ph.p_memsz = PAGE_ALIGN;
            ph.p_align = PAGE_ALIGN;
            phdrs.push_back(ph);
        }
        if (has_debug) {
            Elf64_Phdr ph{};
            ph.p_type = PT_LOAD;
            ph.p_flags = PF_R;
            ph.p_offset = src_file_off;
            ph.p_vaddr = IMAGE_BASE + src_rva;
            ph.p_paddr = ph.p_vaddr;
            ph.p_filesz = src_size;
            ph.p_memsz = src_size;
            ph.p_align = PAGE_ALIGN;
            phdrs.push_back(ph);
        }
        if (has_linemap) {
            Elf64_Phdr ph{};
            ph.p_type = PT_LOAD;
            ph.p_flags = PF_R;
            ph.p_offset = srcmap_file_off;
            ph.p_vaddr = IMAGE_BASE + srcmap_rva;
            ph.p_paddr = ph.p_vaddr;
            ph.p_filesz = srcmap_size;
            ph.p_memsz = srcmap_size;
            ph.p_align = PAGE_ALIGN;
            phdrs.push_back(ph);
        }

        Elf64_Ehdr ehdr{};
        ehdr.e_ident[0] = 0x7F;
        ehdr.e_ident[1] = 'E';
        ehdr.e_ident[2] = 'L';
        ehdr.e_ident[3] = 'F';
        ehdr.e_ident[4] = 2;  // ELFCLASS64
        ehdr.e_ident[5] = 1;  // ELFDATA2LSB
        ehdr.e_ident[6] = 1;  // EV_CURRENT
        ehdr.e_ident[7] = 0;  // ELFOSABI_NONE (SysV)
        ehdr.e_type = ET_EXEC;
        ehdr.e_machine = EM_X86_64;
        ehdr.e_version = 1;
        ehdr.e_entry = IMAGE_BASE + TEXT_RVA;
        ehdr.e_phoff = sizeof(Elf64_Ehdr);
        ehdr.e_shoff = 0;
        ehdr.e_flags = 0;
        ehdr.e_ehsize = sizeof(Elf64_Ehdr);
        ehdr.e_phentsize = sizeof(Elf64_Phdr);
        ehdr.e_phnum = static_cast<std::uint16_t>(phdrs.size());
        ehdr.e_shentsize = 0;
        ehdr.e_shnum = 0;
        ehdr.e_shstrndx = 0;

        std::vector<std::uint8_t> elf;
        elf.reserve(srcmap_file_off + srcmap_file_sz);
        append(elf, ehdr);
        for (const auto& ph : phdrs) {
            append(elf, ph);
        }
        pad_to(elf, text_file_off);
        elf.insert(elf.end(), text.begin(), text.end());
        pad_to(elf, data_file_off);
        elf.insert(elf.end(), data.begin(), data.end());
        pad_to(elf, data_file_off + data_file_sz);

        if (has_debug) {
            for (char c : cfg.debug_source) {
                elf.push_back(static_cast<std::uint8_t>(c));
            }
            elf.push_back(0);
            pad_to(elf, src_file_off + src_file_sz);
        }

        if (has_linemap) {
            std::uint32_t count = static_cast<std::uint32_t>(cfg.line_map.size());
            emit32(elf, count);
            for (const auto& entry : cfg.line_map) {
                emit32(elf, entry.code_offset);
                emit32(elf, entry.line);
            }
            pad_to(elf, srcmap_file_off + srcmap_file_sz);
        }

        return elf;
    }

    static std::vector<std::string> validate_elf(const std::vector<std::uint8_t>& elf_data) {
        std::vector<std::string> errors;
        if (elf_data.size() < sizeof(Elf64_Ehdr)) {
            errors.push_back("ELF too small for header");
            return errors;
        }
        Elf64_Ehdr ehdr{};
        std::memcpy(&ehdr, elf_data.data(), sizeof(ehdr));
        if (ehdr.e_ident[0] != 0x7F || ehdr.e_ident[1] != 'E' ||
            ehdr.e_ident[2] != 'L' || ehdr.e_ident[3] != 'F') {
            errors.push_back("bad ELF magic");
            return errors;
        }
        if (ehdr.e_ident[4] != 2 || ehdr.e_ident[5] != 1) {
            errors.push_back("expected 64-bit little-endian ELF");
        }
        if (ehdr.e_machine != EM_X86_64) {
            errors.push_back("expected x86-64 ELF machine");
        }
        if (ehdr.e_phnum == 0 || ehdr.e_phoff + ehdr.e_phnum * sizeof(Elf64_Phdr) > elf_data.size()) {
            errors.push_back("program headers extend past EOF");
            return errors;
        }
        bool entry_in_exec = false;
        for (std::uint16_t i = 0; i < ehdr.e_phnum; ++i) {
            Elf64_Phdr ph{};
            std::memcpy(&ph, elf_data.data() + ehdr.e_phoff + i * sizeof(Elf64_Phdr), sizeof(ph));
            if (ph.p_type != PT_LOAD) continue;
            if (ph.p_offset + ph.p_filesz > elf_data.size()) {
                errors.push_back(std::format("PT_LOAD[{}] extends past EOF", i));
            }
            if ((ph.p_offset % PAGE_ALIGN) != (ph.p_vaddr % PAGE_ALIGN)) {
                errors.push_back(std::format("PT_LOAD[{}] offset/vaddr page congruence broken", i));
            }
            if ((ph.p_flags & PF_X) && ehdr.e_entry >= ph.p_vaddr && ehdr.e_entry < ph.p_vaddr + ph.p_memsz) {
                entry_in_exec = true;
            }
        }
        if (!entry_in_exec) {
            errors.push_back("e_entry does not fall inside an executable PT_LOAD segment");
        }
        return errors;
    }

private:
    static std::size_t align_up(std::size_t v, std::size_t a) { return (v + a - 1) & ~(a - 1); }
    static void pad_to(std::vector<std::uint8_t>& v, std::size_t s) { if (v.size() < s) v.resize(s, 0); }

    template<typename T>
    static void append(std::vector<std::uint8_t>& v, const T& t) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(&t);
        v.insert(v.end(), p, p + sizeof(T));
    }

    static void emit8(std::vector<std::uint8_t>& v, std::uint8_t b) { v.push_back(b); }
    static void emit32(std::vector<std::uint8_t>& v, std::uint32_t d) {
        v.push_back(static_cast<std::uint8_t>(d & 0xFF));
        v.push_back(static_cast<std::uint8_t>((d >> 8) & 0xFF));
        v.push_back(static_cast<std::uint8_t>((d >> 16) & 0xFF));
        v.push_back(static_cast<std::uint8_t>((d >> 24) & 0xFF));
    }
    static void emit64(std::vector<std::uint8_t>& v, std::uint64_t q) {
        emit32(v, static_cast<std::uint32_t>(q & 0xFFFFFFFFULL));
        emit32(v, static_cast<std::uint32_t>(q >> 32));
    }

    static std::int32_t checked_rel32(std::int64_t delta, const char* what) {
        if (delta < (std::numeric_limits<std::int32_t>::min)() ||
            delta > (std::numeric_limits<std::int32_t>::max)()) {
            throw std::overflow_error(std::format("{} rel32 overflow: {}", what, delta));
        }
        return static_cast<std::int32_t>(delta);
    }

    static std::int8_t checked_rel8(std::int64_t delta, const char* what) {
        if (delta < -128 || delta > 127) {
            throw std::overflow_error(std::format("{} rel8 overflow: {}", what, delta));
        }
        return static_cast<std::int8_t>(delta);
    }

    static void patch8(std::vector<std::uint8_t>& code, std::size_t fixup_pos, const char* what) {
        std::int64_t delta = static_cast<std::int64_t>(code.size()) - static_cast<std::int64_t>(fixup_pos + 1);
        code[fixup_pos] = static_cast<std::uint8_t>(checked_rel8(delta, what));
    }

    static void patch32(std::vector<std::uint8_t>& code, std::size_t fixup_pos) {
        std::int32_t rel = checked_rel32(
            static_cast<std::int64_t>(code.size()) - static_cast<std::int64_t>(fixup_pos + 4),
            "ELF rel32 patch");
        code[fixup_pos + 0] = static_cast<std::uint8_t>(rel & 0xFF);
        code[fixup_pos + 1] = static_cast<std::uint8_t>((rel >> 8) & 0xFF);
        code[fixup_pos + 2] = static_cast<std::uint8_t>((rel >> 16) & 0xFF);
        code[fixup_pos + 3] = static_cast<std::uint8_t>((rel >> 24) & 0xFF);
    }

    static void fail_slot_overflow(const char* name, std::size_t actual, std::size_t slot_size) {
        throw std::overflow_error(std::format("ELF {} overflowed slot: {} > {} bytes", name, actual, slot_size));
    }

    // Call a local function at target_offset within .text
    static void emit_call_local(std::vector<std::uint8_t>& code, std::size_t target_offset, const char* what) {
        std::size_t pos = code.size();
        std::int32_t rel = checked_rel32(
            static_cast<std::int64_t>(target_offset) - static_cast<std::int64_t>(pos + 5), what);
        emit8(code, 0xE8);
        emit32(code, static_cast<std::uint32_t>(rel));
    }

    // Emit inline null-terminated string print via print_impl (rcx = str)
    static void emit_print_inline(std::vector<std::uint8_t>& code, const char* str, std::size_t len_with_nul) {
        // call $+5+len; db str; pop rcx; call print_impl
        emit8(code, 0xE8);
        emit32(code, static_cast<std::uint32_t>(len_with_nul));
        for (std::size_t i = 0; i < len_with_nul; ++i) {
            emit8(code, static_cast<std::uint8_t>(str[i]));
        }
        emit8(code, 0x59); // pop rcx
        emit_call_local(code, PRINT_OFFSET, "inline print call");
    }

    // Print unsigned decimal in RAX using stack buffer + print_impl
    static void emit_decimal_print(std::vector<std::uint8_t>& code) {
        // preserves rbx, rsi, rdi; clobbers rax, rcx, rdx, r8, r9
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x30); // sub rsp, 0x30
        emit8(code, 0x4C); emit8(code, 0x8D); emit8(code, 0x4C); emit8(code, 0x24); emit8(code, 0x2F); // lea r9, [rsp+0x2F]
        emit8(code, 0x41); emit8(code, 0xC6); emit8(code, 0x01); emit8(code, 0x00); // mov byte [r9], 0
        emit8(code, 0x41); emit8(code, 0xB8); emit32(code, 10); // mov r8d, 10
        std::size_t loop_top = code.size();
        emit8(code, 0x31); emit8(code, 0xD2); // xor edx, edx
        emit8(code, 0x49); emit8(code, 0xF7); emit8(code, 0xF0); // div r8
        emit8(code, 0x80); emit8(code, 0xC2); emit8(code, '0'); // add dl, '0'
        emit8(code, 0x49); emit8(code, 0xFF); emit8(code, 0xC9); // dec r9
        emit8(code, 0x41); emit8(code, 0x88); emit8(code, 0x11); // mov [r9], dl
        emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC0); // test rax, rax
        emit8(code, 0x75);
        std::int8_t back = checked_rel8(static_cast<std::int64_t>(loop_top) - static_cast<std::int64_t>(code.size() + 1), "dec loop");
        emit8(code, static_cast<std::uint8_t>(back));
        emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xC9); // mov rcx, r9
        emit_call_local(code, PRINT_OFFSET, "decimal print call");
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC4); emit8(code, 0x30); // add rsp, 0x30
    }

    // print_impl(const char* rcx) -> SYS_write(1, rcx, strlen(rcx))
    // Preserves Win64 callee-saved regs (rdi, rsi, rbx, rbp, r12-r15)
    static void build_print_impl(std::vector<std::uint8_t>& code) {
        emit8(code, 0x57); // push rdi
        emit8(code, 0x56); // push rsi
        emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC9); // test rcx, rcx
        emit8(code, 0x74); std::size_t jz_done = code.size(); emit8(code, 0);
        // Compute strlen(rcx) into rdx
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCE); // mov rsi, rcx
        emit8(code, 0x31); emit8(code, 0xD2); // xor edx, edx
        std::size_t len_loop = code.size();
        emit8(code, 0x80); emit8(code, 0x3C); emit8(code, 0x16); emit8(code, 0x00); // cmp byte [rsi+rdx], 0
        emit8(code, 0x74); std::size_t jz_write = code.size(); emit8(code, 0);
        emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC2); // inc rdx
        emit8(code, 0xEB);
        emit8(code, static_cast<std::uint8_t>(checked_rel8(
            static_cast<std::int64_t>(len_loop) - static_cast<std::int64_t>(code.size() + 1), "strlen loop")));
        patch8(code, jz_write, "strlen done");
        emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xD2); // test rdx, rdx
        emit8(code, 0x74); std::size_t jz_empty = code.size(); emit8(code, 0);
        // SYS_write(1, rsi, rdx)
        emit8(code, 0xB8); emit32(code, 1); // mov eax, 1 (SYS_write)
        emit8(code, 0xBF); emit32(code, 1); // mov edi, 1 (stdout)
        emit8(code, 0x0F); emit8(code, 0x05); // syscall
        patch8(code, jz_done, "print null");
        patch8(code, jz_empty, "print empty");
        emit8(code, 0x5E); // pop rsi
        emit8(code, 0x5F); // pop rdi
        emit8(code, 0xC3); // ret
    }

    // print_hex_impl(uint64_t rcx) -> writes 16-char uppercase hex to stdout
    static void build_print_hex_impl(std::vector<std::uint8_t>& code) {
        emit8(code, 0x57); // push rdi
        emit8(code, 0x56); // push rsi
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x20); // sub rsp, 0x20
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xC8); // mov rax, rcx
        emit8(code, 0x48); emit8(code, 0x8D); emit8(code, 0x74); emit8(code, 0x24); emit8(code, 0x0F); // lea rsi, [rsp+15]
        emit8(code, 0xB9); emit32(code, 16); // mov ecx, 16
        std::size_t loop = code.size();
        emit8(code, 0x89); emit8(code, 0xC2); // mov edx, eax
        emit8(code, 0x83); emit8(code, 0xE2); emit8(code, 0x0F); // and edx, 0xF
        emit8(code, 0x83); emit8(code, 0xFA); emit8(code, 0x0A); // cmp edx, 10
        emit8(code, 0x72); std::size_t jb_dig = code.size(); emit8(code, 0);
        emit8(code, 0x83); emit8(code, 0xC2); emit8(code, 'A' - 10 - '0'); // add edx, 7
        patch8(code, jb_dig, "hex digit");
        emit8(code, 0x83); emit8(code, 0xC2); emit8(code, '0'); // add edx, '0'
        emit8(code, 0x88); emit8(code, 0x16); // mov [rsi], dl
        emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xCE); // dec rsi
        emit8(code, 0x48); emit8(code, 0xC1); emit8(code, 0xE8); emit8(code, 0x04); // shr rax, 4
        emit8(code, 0xFF); emit8(code, 0xC9); // dec ecx
        emit8(code, 0x75);
        emit8(code, static_cast<std::uint8_t>(checked_rel8(
            static_cast<std::int64_t>(loop) - static_cast<std::int64_t>(code.size() + 1), "hex loop")));
        // SYS_write(1, rsp, 16)
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE6); // mov rsi, rsp
        emit8(code, 0xBA); emit32(code, 16); // mov edx, 16
        emit8(code, 0xBF); emit32(code, 1);  // mov edi, 1
        emit8(code, 0xB8); emit32(code, 1);  // mov eax, 1 (SYS_write)
        emit8(code, 0x0F); emit8(code, 0x05); // syscall
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC4); emit8(code, 0x20); // add rsp, 0x20
        emit8(code, 0x5E); // pop rsi
        emit8(code, 0x5F); // pop rdi
        emit8(code, 0xC3); // ret
    }

    // Emits x86-64 instruction length decoder subroutine:
    // input:  rcx = instruction pointer
    // output: eax = instruction length in bytes (1..15)
    static void emit_insn_len_decoder(std::vector<std::uint8_t>& code) {
        // Saves rbx, rsi, rdi; walks legacy prefixes, REX, 0F escape, ModRM+SIB+disp+imm
        emit8(code, 0x53); // push rbx
        emit8(code, 0x56); // push rsi
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCE); // mov rsi, rcx (start)
        emit8(code, 0x31); emit8(code, 0xDB); // xor ebx, ebx (flags: bit0=66, bit1=REX.W, bit2=has_0F)

        // Legacy prefixes: 66, 67, F0, F2, F3, 2E, 36, 3E, 26, 64, 65
        std::size_t pfx_loop = code.size();
        emit8(code, 0x0F); emit8(code, 0xB6); emit8(code, 0x06); // movzx eax, byte [rsi]
        emit8(code, 0x3C); emit8(code, 0x66); // cmp al, 0x66
        emit8(code, 0x75); std::size_t not_66 = code.size(); emit8(code, 0);
        emit8(code, 0x83); emit8(code, 0xCB); emit8(code, 0x01); // or ebx, 1
        emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6); // inc rsi
        emit8(code, 0xEB); emit8(code, static_cast<std::uint8_t>(checked_rel8(
            static_cast<std::int64_t>(pfx_loop) - static_cast<std::int64_t>(code.size() + 1), "pfx66")));
        patch8(code, not_66, "not 66");

        for (std::uint8_t p : {0x67, 0xF0, 0xF2, 0xF3, 0x2E, 0x36, 0x3E, 0x26, 0x64, 0x65}) {
            emit8(code, 0x3C); emit8(code, p);
            emit8(code, 0x75); std::size_t skip = code.size(); emit8(code, 0);
            emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6); // inc rsi
            emit8(code, 0xEB); emit8(code, static_cast<std::uint8_t>(checked_rel8(
                static_cast<std::int64_t>(pfx_loop) - static_cast<std::int64_t>(code.size() + 1), "pfx")));
            patch8(code, skip, "pfx skip");
        }

        // REX prefix: 0x40..0x4F
        emit8(code, 0x89); emit8(code, 0xC2); // mov edx, eax
        emit8(code, 0x83); emit8(code, 0xE2); emit8(code, 0xF0); // and edx, 0xF0
        emit8(code, 0x83); emit8(code, 0xFA); emit8(code, 0x40); // cmp edx, 0x40
        emit8(code, 0x75); std::size_t no_rex = code.size(); emit8(code, 0);
        emit8(code, 0xA8); emit8(code, 0x08); // test al, 8 (REX.W)
        emit8(code, 0x74); std::size_t no_rexw = code.size(); emit8(code, 0);
        emit8(code, 0x83); emit8(code, 0xCB); emit8(code, 0x02); // or ebx, 2
        patch8(code, no_rexw, "no rexw");
        emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6); // inc rsi
        emit8(code, 0x0F); emit8(code, 0xB6); emit8(code, 0x06); // movzx eax, byte [rsi]
        patch8(code, no_rex, "no rex");

        // Consume primary opcode byte
        emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6); // inc rsi

        // Single-byte no-ModRM opcodes we commonly see: 0xCC (int3), 0x90 (nop), 0xC3 (ret)
        emit8(code, 0x3C); emit8(code, 0xCC);
        emit8(code, 0x0F); emit8(code, 0x84); std::size_t je_done_int3 = code.size(); emit32(code, 0);

        // 0x0F two-byte escape
        emit8(code, 0x3C); emit8(code, 0x0F);
        emit8(code, 0x75); std::size_t not_0f = code.size(); emit8(code, 0);
        emit8(code, 0x83); emit8(code, 0xCB); emit8(code, 0x04); // or ebx, 4
        emit8(code, 0x0F); emit8(code, 0xB6); emit8(code, 0x06); // movzx eax, byte [rsi]
        emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6); // inc rsi
        // UD2 = 0F 0B (2 bytes, no ModRM!)
        emit8(code, 0x3C); emit8(code, 0x0B);
        emit8(code, 0x0F); emit8(code, 0x84); std::size_t je_done_ud2 = code.size(); emit32(code, 0);
        patch8(code, not_0f, "not 0f");

        // Save opcode in r8d
        emit8(code, 0x41); emit8(code, 0x89); emit8(code, 0xC0); // mov r8d, eax

        // Parse ModRM byte: [rsi], inc rsi
        emit8(code, 0x0F); emit8(code, 0xB6); emit8(code, 0x16); // movzx edx, byte [rsi]
        emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6); // inc rsi
        // mod = edx >> 6, rm = edx & 7, reg = (edx >> 3) & 7
        emit8(code, 0x41); emit8(code, 0x89); emit8(code, 0xD1); // mov r9d, edx (save modrm)
        emit8(code, 0x89); emit8(code, 0xD0); // mov eax, edx
        emit8(code, 0xC1); emit8(code, 0xE8); emit8(code, 0x06); // shr eax, 6 (mod)
        emit8(code, 0x83); emit8(code, 0xE2); emit8(code, 0x07); // and edx, 7 (rm)

        // If mod == 3: no SIB, no disp
        emit8(code, 0x83); emit8(code, 0xF8); emit8(code, 0x03);
        emit8(code, 0x74); std::size_t je_mod3 = code.size(); emit8(code, 0);

        // If rm == 4: SIB byte present
        emit8(code, 0x83); emit8(code, 0xFA); emit8(code, 0x04);
        emit8(code, 0x75); std::size_t no_sib = code.size(); emit8(code, 0);
        emit8(code, 0x0F); emit8(code, 0xB6); emit8(code, 0x16); // movzx edx, byte [rsi] (SIB)
        emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6); // inc rsi
        emit8(code, 0x83); emit8(code, 0xE2); emit8(code, 0x07); // and edx, 7 (SIB base)
        patch8(code, no_sib, "no sib");

        // mod == 0 && (rm/base == 5): disp32
        emit8(code, 0x85); emit8(code, 0xC0); // test eax, eax
        emit8(code, 0x75); std::size_t not_mod0 = code.size(); emit8(code, 0);
        emit8(code, 0x83); emit8(code, 0xFA); emit8(code, 0x05);
        emit8(code, 0x75); std::size_t mod0_done = code.size(); emit8(code, 0);
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC6); emit8(code, 0x04); // add rsi, 4
        emit8(code, 0xEB); std::size_t jmp_after_disp0 = code.size(); emit8(code, 0);
        patch8(code, not_mod0, "not mod0");

        // mod == 1: disp8
        emit8(code, 0x83); emit8(code, 0xF8); emit8(code, 0x01);
        emit8(code, 0x75); std::size_t not_mod1 = code.size(); emit8(code, 0);
        emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6); // inc rsi
        emit8(code, 0xEB); std::size_t jmp_after_disp1 = code.size(); emit8(code, 0);
        patch8(code, not_mod1, "not mod1");

        // mod == 2: disp32
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC6); emit8(code, 0x04); // add rsi, 4

        patch8(code, je_mod3, "mod3");
        patch8(code, mod0_done, "mod0 done");
        patch8(code, jmp_after_disp0, "after disp0");
        patch8(code, jmp_after_disp1, "after disp1");



        // Re-check common store-imm opcodes cleanly:
        // If !(ebx & 4): C6 -> +1; C7 -> +4 (or +2 if 66); 80/83 -> +1; 81 -> +4; F6 /0 -> +1; F7 /0 -> +4
        emit8(code, 0xF6); emit8(code, 0xC3); emit8(code, 0x04); // test bl, 4
        emit8(code, 0x75); std::size_t done_imm_0f = code.size(); emit8(code, 0);

        // C7 or 81 -> +4 (or +2 if 66 && !REX.W)
        emit8(code, 0x41); emit8(code, 0x81); emit8(code, 0xF8); emit32(code, 0xC7);
        emit8(code, 0x74); std::size_t is_imm32_1 = code.size(); emit8(code, 0);
        emit8(code, 0x41); emit8(code, 0x81); emit8(code, 0xF8); emit32(code, 0x81);
        emit8(code, 0x75); std::size_t not_imm32 = code.size(); emit8(code, 0);
        patch8(code, is_imm32_1, "is imm32");
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC6); emit8(code, 0x04); // add rsi, 4
        emit8(code, 0xEB); std::size_t jmp_done_imm = code.size(); emit8(code, 0);
        patch8(code, not_imm32, "not imm32");

        // C6 or 83 -> +1
        emit8(code, 0x41); emit8(code, 0x81); emit8(code, 0xF8); emit32(code, 0xC6);
        emit8(code, 0x74); std::size_t is_imm8_1 = code.size(); emit8(code, 0);
        emit8(code, 0x41); emit8(code, 0x81); emit8(code, 0xF8); emit32(code, 0x83);
        emit8(code, 0x75); std::size_t not_imm8 = code.size(); emit8(code, 0);
        patch8(code, is_imm8_1, "is imm8");
        emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6); // inc rsi
        patch8(code, not_imm8, "not imm8");
        patch8(code, jmp_done_imm, "done imm");
        patch8(code, done_imm_0f, "done imm 0f");

        // Done: eax = rsi - rcx
        patch32(code, je_done_int3);
        patch32(code, je_done_ud2);
        emit8(code, 0x48); emit8(code, 0x29); emit8(code, 0xCE); // sub rsi, rcx
        emit8(code, 0x89); emit8(code, 0xF0); // mov eax, esi
        emit8(code, 0x5E); // pop rsi
        emit8(code, 0x5B); // pop rbx
        emit8(code, 0xC3); // ret
    }

    // Linux signal handler (installed via rt_sigaction with SA_SIGINFO | SA_RESTORER)
    // SysV ABI entry: rdi = sig, rsi = siginfo_t*, rdx = ucontext_t*
    // ucontext_t offsets (x86-64 Linux):
    //   REG_RAX = +0x90, REG_RDX = +0x88, REG_RIP = +0xA8, REG_ERR = +0xC0
    void build_crash_handler(
        std::vector<std::uint8_t>& code,
        std::size_t user_code_offset,
        std::size_t user_code_size,
        std::size_t srcmap_rva,
        std::size_t src_rva,
        std::size_t data_rva,
        ast::HealingMode healing_mode
    ) {
        // First 8 bytes of slot: rt_sigreturn trampoline! (offset CRASH_HANDLER_OFFSET + 0)
        // Wait: entry of handler is at CRASH_HANDLER_OFFSET, so put trampoline right after handler
        // and return its offset via a helper! Actually, even simpler:
        // Handler starts at CRASH_HANDLER_OFFSET. We jump over the 7-byte sigreturn trampoline?
        // No, better: put `jmp handler_body` (2 bytes) at +0, `mov eax, 15; syscall` (7 bytes) at +2!
        // Then sa_restorer = CRASH_HANDLER_OFFSET + 2, sa_handler = CRASH_HANDLER_OFFSET + 0!
        emit8(code, 0xEB); emit8(code, 0x07); // jmp +7 -> handler_body (at +9)
        // +2: sa_restorer (SYS_rt_sigreturn = 15)
        emit8(code, 0xB8); emit32(code, 15);  // mov eax, 15
        emit8(code, 0x0F); emit8(code, 0x05); // syscall

        // +9: handler_body(int sig [rdi], siginfo_t* info [rsi], ucontext_t* uctx [rdx])
        emit8(code, 0x55); // push rbp
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE5); // mov rbp, rsp
        emit8(code, 0x53); // push rbx
        emit8(code, 0x41); emit8(code, 0x54); // push r12 (sig)
        emit8(code, 0x41); emit8(code, 0x55); // push r13 (siginfo_t*)
        emit8(code, 0x41); emit8(code, 0x56); // push r14 (ucontext_t*)
        emit8(code, 0x41); emit8(code, 0x57); // push r15 (crash RIP)
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x28); // sub rsp, 0x28

        emit8(code, 0x41); emit8(code, 0x89); emit8(code, 0xFC); // mov r12d, edi (sig)
        emit8(code, 0x49); emit8(code, 0x89); emit8(code, 0xF5); // mov r13, rsi (siginfo)
        emit8(code, 0x49); emit8(code, 0x89); emit8(code, 0xD6); // mov r14, rdx (ucontext)
        emit8(code, 0x4D); emit8(code, 0x8B); emit8(code, 0xBE); emit32(code, 0xA8); // mov r15, [r14 + 0xA8] (REG_RIP)

        // Banner
        emit_print_inline(code, "\n=== SABLE CRASH DETECTED ===\n\0", 31);

        // Identify signal -> print matching Sable exception name
        // SIGSEGV (11) or SIGBUS (7) -> ACCESS_VIOLATION
        emit8(code, 0x41); emit8(code, 0x83); emit8(code, 0xFC); emit8(code, 11);
        emit8(code, 0x74); std::size_t is_av1 = code.size(); emit8(code, 0);
        emit8(code, 0x41); emit8(code, 0x83); emit8(code, 0xFC); emit8(code, 7);
        emit8(code, 0x75); std::size_t not_av = code.size(); emit8(code, 0);
        patch8(code, is_av1, "is av");
        emit_print_inline(code, "  Exception: ACCESS_VIOLATION\n\0", 31);
        emit8(code, 0xE9); std::size_t jmp_after_ex1 = code.size(); emit32(code, 0);
        patch8(code, not_av, "not av");

        // SIGFPE (8) -> INTEGER_DIVIDE_BY_ZERO
        emit8(code, 0x41); emit8(code, 0x83); emit8(code, 0xFC); emit8(code, 8);
        emit8(code, 0x75); std::size_t not_fpe = code.size(); emit8(code, 0);
        emit_print_inline(code, "  Exception: INTEGER_DIVIDE_BY_ZERO\n\0", 37);
        emit8(code, 0xE9); std::size_t jmp_after_ex2 = code.size(); emit32(code, 0);
        patch8(code, not_fpe, "not fpe");

        // SIGILL (4) -> ILLEGAL_INSTRUCTION
        emit8(code, 0x41); emit8(code, 0x83); emit8(code, 0xFC); emit8(code, 4);
        emit8(code, 0x75); std::size_t not_ill = code.size(); emit8(code, 0);
        emit_print_inline(code, "  Exception: ILLEGAL_INSTRUCTION\n\0", 34);
        emit8(code, 0xE9); std::size_t jmp_after_ex3 = code.size(); emit32(code, 0);
        patch8(code, not_ill, "not ill");

        // SIGTRAP (5) -> BREAKPOINT
        emit8(code, 0x41); emit8(code, 0x83); emit8(code, 0xFC); emit8(code, 5);
        emit8(code, 0x75); std::size_t not_trap = code.size(); emit8(code, 0);
        emit_print_inline(code, "  Exception: BREAKPOINT\n\0", 25);
        emit8(code, 0xE9); std::size_t jmp_after_ex4 = code.size(); emit32(code, 0);
        patch8(code, not_trap, "not trap");

        emit_print_inline(code, "  Exception: UNKNOWN\n\0", 22);

        patch32(code, jmp_after_ex1);
        patch32(code, jmp_after_ex2);
        patch32(code, jmp_after_ex3);
        patch32(code, jmp_after_ex4);

        // Print RIP
        emit_print_inline(code, "  RIP: 0x\0", 10);
        emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xF9); // mov rcx, r15
        emit_call_local(code, PRINT_HEX_OFFSET, "crash rip hex");
        emit_print_inline(code, "\n\0", 2);

        // Source line map lookup if srcmap_rva != 0
        if (srcmap_rva != 0) {
            // user_off = r15 - (IMAGE_BASE + TEXT_RVA + user_code_offset)
            std::uint64_t user_base = IMAGE_BASE + TEXT_RVA + user_code_offset;
            emit8(code, 0x48); emit8(code, 0xB8); emit64(code, user_base); // mov rax, user_base
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xF9); // mov rcx, r15
            emit8(code, 0x48); emit8(code, 0x29); emit8(code, 0xC1); // sub rcx, rax (user_off)
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xF9); emit32(code, static_cast<std::uint32_t>(user_code_size));
            emit8(code, 0x0F); emit8(code, 0x83); std::size_t jae_no_line = code.size(); emit32(code, 0);

            // Walk srcmap: [uint32 count] followed by count * {uint32 code_offset, uint32 line}
            emit8(code, 0x48); emit8(code, 0xBB); emit64(code, IMAGE_BASE + srcmap_rva); // mov rbx, srcmap_va
            emit8(code, 0x8B); emit8(code, 0x13); // mov edx, [rbx] (count)
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC3); emit8(code, 0x04); // add rbx, 4
            emit8(code, 0x31); emit8(code, 0xC0); // xor eax, eax (best_line = 0)
            std::size_t map_loop = code.size();
            emit8(code, 0x85); emit8(code, 0xD2); // test edx, edx
            emit8(code, 0x74); std::size_t map_done = code.size(); emit8(code, 0);
            emit8(code, 0x39); emit8(code, 0x0B); // cmp [rbx], ecx (entry.code_offset <= user_off)
            emit8(code, 0x77); std::size_t map_gt = code.size(); emit8(code, 0);
            emit8(code, 0x8B); emit8(code, 0x43); emit8(code, 0x04); // mov eax, [rbx+4] (best_line = entry.line)
            patch8(code, map_gt, "map gt");
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC3); emit8(code, 0x08); // add rbx, 8
            emit8(code, 0xFF); emit8(code, 0xCA); // dec edx
            emit8(code, 0xEB);
            emit8(code, static_cast<std::uint8_t>(checked_rel8(
                static_cast<std::int64_t>(map_loop) - static_cast<std::int64_t>(code.size() + 1), "map loop")));
            patch8(code, map_done, "map done");

            emit8(code, 0x85); emit8(code, 0xC0); // test eax, eax
            emit8(code, 0x74); std::size_t no_best = code.size(); emit8(code, 0);
            emit8(code, 0x50); // push rax (best_line)
            emit_print_inline(code, "  Location: line \0", 18);
            emit8(code, 0x58); // pop rax
            emit_decimal_print(code);
            emit_print_inline(code, "\n\0", 2);
            patch8(code, no_best, "no best line");
            patch32(code, jae_no_line);
        }

        if (healing_mode == ast::HealingMode::Auto) {
            // Auto-heal: decode faulting instruction length, zero RAX/RDX on div0 or AV load, advance REG_RIP
            // If SIGFPE (8): zero REG_RAX (+0x90) and REG_RDX (+0x88)
            emit8(code, 0x41); emit8(code, 0x83); emit8(code, 0xFC); emit8(code, 8);
            emit8(code, 0x75); std::size_t not_heal_fpe = code.size(); emit8(code, 0);
            emit8(code, 0x49); emit8(code, 0xC7); emit8(code, 0x86); emit32(code, 0x90); emit32(code, 0); // mov qword [r14+0x90], 0
            emit8(code, 0x49); emit8(code, 0xC7); emit8(code, 0x86); emit32(code, 0x88); emit32(code, 0); // mov qword [r14+0x88], 0
            patch8(code, not_heal_fpe, "not heal fpe");

            // If SIGSEGV/SIGBUS and read fault (!(REG_ERR & 2)): zero REG_RAX (+0x90) so loaded value is safely 0
            emit8(code, 0x41); emit8(code, 0x83); emit8(code, 0xFC); emit8(code, 11);
            emit8(code, 0x75); std::size_t not_heal_av = code.size(); emit8(code, 0);
            emit8(code, 0x41); emit8(code, 0xF6); emit8(code, 0x86); emit32(code, 0xC0); emit8(code, 0x02); // test byte [r14+0xC0], 2
            emit8(code, 0x75); std::size_t av_is_write = code.size(); emit8(code, 0);
            emit8(code, 0x49); emit8(code, 0xC7); emit8(code, 0x86); emit32(code, 0x90); emit32(code, 0); // mov qword [r14+0x90], 0
            patch8(code, av_is_write, "av write");
            patch8(code, not_heal_av, "not heal av");

            // Call insn_len_decoder(rcx = r15)
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xF9); // mov rcx, r15
            emit8(code, 0xE8); std::size_t call_dec_fixup = code.size(); emit32(code, 0);
            // Advance [r14 + 0xA8] (REG_RIP) by eax
            emit8(code, 0x48); emit8(code, 0x98); // cdqe
            emit8(code, 0x49); emit8(code, 0x01); emit8(code, 0x86); emit32(code, 0xA8); // add [r14+0xA8], rax

            emit_print_inline(code, "  [HEAL] skipped faulting instruction, continuing\n\0", 51);

            // Epilogue: return to kernel via sa_restorer (rt_sigreturn)
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC4); emit8(code, 0x28);
            emit8(code, 0x41); emit8(code, 0x5F);
            emit8(code, 0x41); emit8(code, 0x5E);
            emit8(code, 0x41); emit8(code, 0x5D);
            emit8(code, 0x41); emit8(code, 0x5C);
            emit8(code, 0x5B);
            emit8(code, 0x5D);
            emit8(code, 0xC3);

            // Emit instruction length decoder subroutine right here
            patch32(code, call_dec_fixup);
            emit_insn_len_decoder(code);
        } else {
            // Non-auto healing (Freeze / Off): exit with 128 + sig
            emit8(code, 0x44); emit8(code, 0x89); emit8(code, 0xE7); // mov edi, r12d
            emit8(code, 0x81); emit8(code, 0xC7); emit32(code, 128); // add edi, 128
            emit8(code, 0xB8); emit32(code, 231); // SYS_exit_group
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0xEB); emit8(code, 0xFE);
        }
        (void)src_rva;
        (void)data_rva;
    }

    // Emit Linux signal handler installer helper (called from _start when healing != Off,
    // and also used as the AddVectoredExceptionHandler shim!).
    // Installs crash_handler_va with SA_SIGINFO|SA_RESTORER for SIGSEGV(11), SIGBUS(7), SIGFPE(8), SIGILL(4), SIGTRAP(5).
    static void emit_install_signal_handlers(std::vector<std::uint8_t>& code) {
        // struct kernel_sigaction { void* sa_handler; uint64_t sa_flags; void* sa_restorer; uint64_t sa_mask; } (32 bytes)
        emit8(code, 0x57); // push rdi
        emit8(code, 0x56); // push rsi
        emit8(code, 0x53); // push rbx
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x28); // sub rsp, 0x28

        std::uint64_t handler_va = IMAGE_BASE + TEXT_RVA + CRASH_HANDLER_OFFSET;
        std::uint64_t restorer_va = handler_va + 2;
        constexpr std::uint64_t SA_FLAGS = 0x04000004ULL; // SA_RESTORER (0x04000000) | SA_SIGINFO (0x04)

        emit8(code, 0x48); emit8(code, 0xB8); emit64(code, handler_va);
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x04); emit8(code, 0x24); // [rsp+0] = handler
        emit8(code, 0x48); emit8(code, 0xB8); emit64(code, SA_FLAGS);
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x44); emit8(code, 0x24); emit8(code, 0x08); // [rsp+8] = flags
        emit8(code, 0x48); emit8(code, 0xB8); emit64(code, restorer_va);
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x44); emit8(code, 0x24); emit8(code, 0x10); // [rsp+16] = restorer
        emit8(code, 0x48); emit8(code, 0xC7); emit8(code, 0x44); emit8(code, 0x24); emit8(code, 0x18); emit32(code, 0); // [rsp+24] = mask=0

        for (int sig : {11, 7, 8, 4, 5}) {
            emit8(code, 0xBF); emit32(code, static_cast<std::uint32_t>(sig)); // edi = sig
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE6); // rsi = &act
            emit8(code, 0x31); emit8(code, 0xD2); // rdx = NULL
            emit8(code, 0x41); emit8(code, 0xBA); emit32(code, 8); // r10d = 8 (sizeof sigset_t)
            emit8(code, 0xB8); emit32(code, 13); // eax = 13 (SYS_rt_sigaction)
            emit8(code, 0x0F); emit8(code, 0x05); // syscall
        }

        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC4); emit8(code, 0x28);
        emit8(code, 0x5B); // pop rbx
        emit8(code, 0x5E); // pop rsi
        emit8(code, 0x5F); // pop rdi
        emit8(code, 0xB8); emit32(code, 1); // return non-null handle
        emit8(code, 0xC3);
    }

    // Build all 32 Linux syscall runtime shims (Win64 ABI -> Linux x86-64 syscalls)
    void build_runtime_shims(
        std::vector<std::uint8_t>& code,
        std::size_t data_rva,
        std::array<std::uint64_t, iat_idx::Count>& shim_addrs
    ) {
        auto addr_here = [&]() -> std::uint64_t {
            return IMAGE_BASE + TEXT_RVA + code.size();
        };

        // 1. stub_ret0: xor eax, eax; ret
        std::uint64_t stub_ret0 = addr_here();
        emit8(code, 0x31); emit8(code, 0xC0); emit8(code, 0xC3);

        // 2. stub_ret1: mov eax, 1; ret (GetProcessHeap, AllocConsole, SetConsoleTitleA, SetConsoleMode)
        std::uint64_t stub_ret1 = addr_here();
        emit8(code, 0xB8); emit32(code, 1); emit8(code, 0xC3);

        // 3. ExitProcess(rcx = code) -> SYS_exit_group(231, rdi = rcx & 0xFF)
        std::uint64_t fn_exit = addr_here();
        emit8(code, 0x0F); emit8(code, 0xB6); emit8(code, 0xF9); // movzx edi, cl
        emit8(code, 0xB8); emit32(code, 231); // SYS_exit_group
        emit8(code, 0x0F); emit8(code, 0x05);
        emit8(code, 0xEB); emit8(code, 0xFE);

        // 4. GetCurrentProcessId() -> SYS_getpid(39)
        std::uint64_t fn_getpid = addr_here();
        emit8(code, 0xB8); emit32(code, 39);
        emit8(code, 0x0F); emit8(code, 0x05);
        emit8(code, 0xC3);

        // 5. GetStdHandle(rcx) -> -11->1, -12->2, -10->0
        std::uint64_t fn_getstd = addr_here();
        emit8(code, 0xB8); emit32(code, 1);
        emit8(code, 0x83); emit8(code, 0xF9); emit8(code, static_cast<std::uint8_t>(-10));
        emit8(code, 0x75); emit8(code, 0x03);
        emit8(code, 0x31); emit8(code, 0xC0); emit8(code, 0xC3);
        emit8(code, 0x83); emit8(code, 0xF9); emit8(code, static_cast<std::uint8_t>(-12));
        emit8(code, 0x75); emit8(code, 0x06);
        emit8(code, 0xB8); emit32(code, 2); emit8(code, 0xC3);
        emit8(code, 0xC3);

        // 6. Sleep(rcx = ms) -> SYS_nanosleep(35, &ts, NULL)
        std::uint64_t fn_sleep = addr_here();
        emit8(code, 0x57); emit8(code, 0x56); // push rdi; push rsi
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x18); // sub rsp, 24
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xC8); // mov rax, rcx
        emit8(code, 0x31); emit8(code, 0xD2); // xor edx, edx
        emit8(code, 0x41); emit8(code, 0xB8); emit32(code, 1000); // mov r8d, 1000
        emit8(code, 0x49); emit8(code, 0xF7); emit8(code, 0xF0); // div r8 (rax=sec, rdx=ms_rem)
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x04); emit8(code, 0x24); // [rsp]=sec
        emit8(code, 0x48); emit8(code, 0x69); emit8(code, 0xD2); emit32(code, 1000000); // imul rdx, rdx, 1000000
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x54); emit8(code, 0x24); emit8(code, 0x08); // [rsp+8]=nsec
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE7); // mov rdi, rsp
        emit8(code, 0x31); emit8(code, 0xF6); // xor esi, esi
        emit8(code, 0xB8); emit32(code, 35); // SYS_nanosleep
        emit8(code, 0x0F); emit8(code, 0x05);
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC4); emit8(code, 0x18);
        emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);

        // 7. GetTickCount64() -> SYS_clock_gettime(228, CLOCK_MONOTONIC=1, &ts) -> sec*1000 + nsec/1000000
        std::uint64_t fn_tick = addr_here();
        emit8(code, 0x57); emit8(code, 0x56);
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x18);
        emit8(code, 0xBF); emit32(code, 1); // CLOCK_MONOTONIC
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE6); // rsi = rsp
        emit8(code, 0xB8); emit32(code, 228); // SYS_clock_gettime
        emit8(code, 0x0F); emit8(code, 0x05);
        emit8(code, 0x48); emit8(code, 0x8B); emit8(code, 0x04); emit8(code, 0x24); // rax = sec
        emit8(code, 0x48); emit8(code, 0x69); emit8(code, 0xC8); emit32(code, 1000); // imul rcx, rax, 1000
        emit8(code, 0x48); emit8(code, 0x8B); emit8(code, 0x44); emit8(code, 0x24); emit8(code, 0x08); // rax = nsec
        emit8(code, 0x31); emit8(code, 0xD2);
        emit8(code, 0x41); emit8(code, 0xB8); emit32(code, 1000000);
        emit8(code, 0x49); emit8(code, 0xF7); emit8(code, 0xF0); // rax = nsec / 1e6
        emit8(code, 0x48); emit8(code, 0x01); emit8(code, 0xC8); // add rax, rcx
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC4); emit8(code, 0x18);
        emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);

        // 8. HeapAlloc(rcx=heap, rdx=flags, r8=size) -> O(1) power-of-two segregated free-list + 8MB arena + THP mmap
        // Layout at heap_state_va (in .data, 4KB zeroed):
        //   +0x00: uint32 spinlock
        //   +0x08: uint64 arena_cur
        //   +0x10: uint64 arena_end
        //   +0x20..+0x9F: uint64 freelist[16] (payload sizes 32, 64, 128, ..., 1MB)
        // Header at [user_ptr - 32]:
        //   [user_ptr - 32]: uint64 total_bytes (payload + 32, or mmap_size)
        //   [user_ptr - 24]: uint64 tag (1 = direct mmap, 0x100 + bucket = pooled)
        std::uint64_t fn_heap_alloc = addr_here();
        {
            std::uint64_t heap_state_va = IMAGE_BASE + data_rva + HEAP_STATE_OFFSET;
            // Save Win64 callee-saved regs: rbx, rdi, rsi, r12, r13
            emit8(code, 0x53); // push rbx
            emit8(code, 0x57); // push rdi
            emit8(code, 0x56); // push rsi
            emit8(code, 0x41); emit8(code, 0x54); // push r12 (flags)
            emit8(code, 0x41); emit8(code, 0x55); // push r13 (bucket)
            emit8(code, 0x49); emit8(code, 0x89); emit8(code, 0xD4); // mov r12, rdx (save flags)

            // If size > 1MB (0x100000): direct SYS_mmap (+ MADV_HUGEPAGE if >= 2MB)
            emit8(code, 0x49); emit8(code, 0x81); emit8(code, 0xF8); emit32(code, 1024 * 1024);
            emit8(code, 0x0F); emit8(code, 0x86); std::size_t jbe_pooled = code.size(); emit32(code, 0);

            // Large allocation path: rbx = align_up(r8 + 32, 4096)
            emit8(code, 0x49); emit8(code, 0x8D); emit8(code, 0x98); emit32(code, 32 + 4095); // lea rbx, [r8+4127]
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xE3); emit32(code, 0xFFFFF000); // and rbx, ~4095
            emit8(code, 0x31); emit8(code, 0xFF); // rdi = 0
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xDE); // rsi = rbx
            emit8(code, 0xBA); emit32(code, 3); // PROT_READ|PROT_WRITE
            emit8(code, 0x41); emit8(code, 0xBA); emit32(code, 0x22); // MAP_PRIVATE|MAP_ANONYMOUS
            emit8(code, 0x49); emit8(code, 0xC7); emit8(code, 0xC0); emit32(code, static_cast<std::uint32_t>(-1));
            emit8(code, 0x45); emit8(code, 0x31); emit8(code, 0xC9);
            emit8(code, 0xB8); emit32(code, 9); // SYS_mmap
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x48); emit8(code, 0x3D); emit32(code, 0xFFFFF000);
            emit8(code, 0x72); std::size_t mmap_ok = code.size(); emit8(code, 0);
            emit8(code, 0x31); emit8(code, 0xC0);
            emit8(code, 0xE9); std::size_t jmp_ret_fail = code.size(); emit32(code, 0);
            patch8(code, mmap_ok, "mmap ok");

            // If rbx >= 2MB: hint MADV_HUGEPAGE (14) via SYS_madvise (28) to slash page faults on huge SIMD arrays
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xFB); emit32(code, 2 * 1024 * 1024);
            emit8(code, 0x72); std::size_t skip_thp = code.size(); emit8(code, 0);
            emit8(code, 0x50); // save rax
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xC7); // rdi = ptr
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xDE); // rsi = len
            emit8(code, 0xBA); emit32(code, 14); // MADV_HUGEPAGE
            emit8(code, 0xB8); emit32(code, 28); // SYS_madvise
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x58); // restore rax
            patch8(code, skip_thp, "skip thp");

            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x18); // [rax] = mapped_size
            emit8(code, 0x48); emit8(code, 0xC7); emit8(code, 0x40); emit8(code, 0x08); emit32(code, 1); // [rax+8] = 1 (mmap)
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC0); emit8(code, 0x20); // return ptr + 32
            emit8(code, 0xE9); std::size_t jmp_ret_large = code.size(); emit32(code, 0);

            // Pooled path: size <= 1MB
            patch32(code, jbe_pooled);
            // r8 = max(r8, 32)
            emit8(code, 0x49); emit8(code, 0x83); emit8(code, 0xF8); emit8(code, 32);
            emit8(code, 0x73); emit8(code, 0x06); // jae +6
            emit8(code, 0x41); emit8(code, 0xB8); emit32(code, 32); // mov r8d, 32 (6 bytes)

            // bucket r13 = bsr(r8 - 1) - 4  (32->0, 33..64->1, ..., 1M->15)
            emit8(code, 0x49); emit8(code, 0x8D); emit8(code, 0x48); emit8(code, 0xFF); // lea rcx, [r8-1]
            emit8(code, 0x4C); emit8(code, 0x0F); emit8(code, 0xBD); emit8(code, 0xE9); // bsr r13, rcx
            emit8(code, 0x49); emit8(code, 0x83); emit8(code, 0xED); emit8(code, 0x04); // sub r13, 4

            // rbx = (32 << r13) + 32  (payload_size = 32 << r13, total = payload + 32)
            emit8(code, 0x44); emit8(code, 0x89); emit8(code, 0xE9); // mov ecx, r13d
            emit8(code, 0xBB); emit32(code, 32); // mov ebx, 32
            emit8(code, 0x48); emit8(code, 0xD3); emit8(code, 0xE3); // shl rbx, cl (payload_size)

            // Acquire spinlock at heap_state_va (rdi) only if multi_threaded ([rdi+0x18] != 0)
            emit8(code, 0x48); emit8(code, 0xBF); emit64(code, heap_state_va);
            emit8(code, 0x83); emit8(code, 0x7F); emit8(code, 0x18); emit8(code, 0x00); // cmp dword [rdi+0x18], 0
            emit8(code, 0x74); std::size_t skip_alock = code.size(); emit8(code, 0);
            std::size_t spin_alloc = code.size();
            emit8(code, 0xB8); emit32(code, 1);
            emit8(code, 0x87); emit8(code, 0x07); // xchg [rdi], eax
            emit8(code, 0x85); emit8(code, 0xC0);
            emit8(code, 0x74); std::size_t got_lock = code.size(); emit8(code, 0);
            emit8(code, 0xF3); emit8(code, 0x90); // pause
            emit8(code, 0xEB); emit8(code, static_cast<std::uint8_t>(checked_rel8(
                static_cast<std::int64_t>(spin_alloc) - static_cast<std::int64_t>(code.size() + 1), "heap spin")));
            patch8(code, got_lock, "got heap lock");
            patch8(code, skip_alock, "skip alloc lock");

            // Check freelist[r13] at [rdi + 0x20 + r13*8]
            emit8(code, 0x4A); emit8(code, 0x8B); emit8(code, 0x44); emit8(code, 0xEF); emit8(code, 0x20); // mov rax, [rdi + r13*8 + 0x20]
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC0); // test rax, rax
            emit8(code, 0x74); std::size_t fl_empty = code.size(); emit8(code, 0);

            // Pop from freelist[r13]
            emit8(code, 0x48); emit8(code, 0x8B); emit8(code, 0x10); // mov rdx, [rax] (next)
            emit8(code, 0x4A); emit8(code, 0x89); emit8(code, 0x54); emit8(code, 0xEF); emit8(code, 0x20); // mov [rdi + r13*8 + 0x20], rdx
            emit8(code, 0xC7); emit8(code, 0x07); emit32(code, 0); // unlock!
            // If HEAP_ZERO_MEMORY (r12 & 8): zero rbx bytes at rax using rep stosq
            emit8(code, 0x41); emit8(code, 0xF6); emit8(code, 0xC4); emit8(code, 0x08); // test r12b, 8
            emit8(code, 0x74); std::size_t no_zero = code.size(); emit8(code, 0);
            emit8(code, 0x50); // push rax
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xC7); // mov rdi, rax
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xD9); // mov rcx, rbx
            emit8(code, 0x48); emit8(code, 0xC1); emit8(code, 0xE9); emit8(code, 0x03); // shr rcx, 3
            emit8(code, 0x31); emit8(code, 0xC0); // xor eax, eax
            emit8(code, 0xF3); emit8(code, 0x48); emit8(code, 0xAB); // rep stosq
            emit8(code, 0x58); // pop rax
            patch8(code, no_zero, "fl no zero");
            emit8(code, 0xE9); std::size_t jmp_ret_fl = code.size(); emit32(code, 0);

            // Freelist empty -> bump allocate (rbx + 32) from 8MB arena
            patch8(code, fl_empty, "fl empty");
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC3); emit8(code, 0x20); // add rbx, 32 (total)
            emit8(code, 0x48); emit8(code, 0x8B); emit8(code, 0x47); emit8(code, 0x08); // rax = cur
            emit8(code, 0x48); emit8(code, 0x8D); emit8(code, 0x0C); emit8(code, 0x18); // rcx = cur + total
            emit8(code, 0x48); emit8(code, 0x3B); emit8(code, 0x4F); emit8(code, 0x10); // cmp rcx, end
            emit8(code, 0x76); std::size_t fits = code.size(); emit8(code, 0);

            // Refill 8MB arena via SYS_mmap (already zeroed by kernel!)
            emit8(code, 0x57); // save rdi
            emit8(code, 0x31); emit8(code, 0xFF);
            emit8(code, 0xBE); emit32(code, 8 * 1024 * 1024); // 8MB
            emit8(code, 0xBA); emit32(code, 3);
            emit8(code, 0x41); emit8(code, 0xBA); emit32(code, 0x22);
            emit8(code, 0x49); emit8(code, 0xC7); emit8(code, 0xC0); emit32(code, static_cast<std::uint32_t>(-1));
            emit8(code, 0x45); emit8(code, 0x31); emit8(code, 0xC9);
            emit8(code, 0xB8); emit32(code, 9); // SYS_mmap
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x5F); // restore rdi
            emit8(code, 0x48); emit8(code, 0x8D); emit8(code, 0x90); emit32(code, 8 * 1024 * 1024);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x57); emit8(code, 0x10); // end = rax + 8MB
            emit8(code, 0x48); emit8(code, 0x8D); emit8(code, 0x0C); emit8(code, 0x18); // rcx = rax + total

            patch8(code, fits, "arena fits");
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x4F); emit8(code, 0x08); // cur = rcx
            emit8(code, 0xC7); emit8(code, 0x07); emit32(code, 0); // unlock
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x18); // [rax] = total
            emit8(code, 0x4D); emit8(code, 0x8D); emit8(code, 0x95); emit32(code, 0x100); // lea r10, [r13 + 0x100]
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0x50); emit8(code, 0x08); // [rax+8] = 0x100 + bucket
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC0); emit8(code, 0x20); // return ptr + 32

            patch32(code, jmp_ret_fail);
            patch32(code, jmp_ret_large);
            patch32(code, jmp_ret_fl);
            emit8(code, 0x41); emit8(code, 0x5D); // pop r13
            emit8(code, 0x41); emit8(code, 0x5C); // pop r12
            emit8(code, 0x5E); // pop rsi
            emit8(code, 0x5F); // pop rdi
            emit8(code, 0x5B); // pop rbx
            emit8(code, 0xC3);
        }

        // 9. HeapFree(rcx=heap, rdx=flags, r8=ptr) -> O(1) push onto segregated free-list or SYS_munmap
        std::uint64_t fn_heap_free = addr_here();
        {
            std::uint64_t heap_state_va = IMAGE_BASE + data_rva + HEAP_STATE_OFFSET;
            emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x4D); emit8(code, 0x85); emit8(code, 0xC0); // test r8, r8
            emit8(code, 0x74); std::size_t jz_null = code.size(); emit8(code, 0);
            emit8(code, 0x49); emit8(code, 0x8B); emit8(code, 0x40); emit8(code, 0xE8); // mov rax, [r8-24] (tag)
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xF8); emit8(code, 0x01); // cmp rax, 1 (mmap?)
            emit8(code, 0x75); std::size_t not_mmap = code.size(); emit8(code, 0);
            // Direct munmap path
            emit8(code, 0x49); emit8(code, 0x8D); emit8(code, 0x78); emit8(code, 0xE0); // lea rdi, [r8-32]
            emit8(code, 0x48); emit8(code, 0x8B); emit8(code, 0x37); // mov rsi, [rdi]
            emit8(code, 0xB8); emit32(code, 11); // SYS_munmap
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0xEB); std::size_t jmp_done_mmap = code.size(); emit8(code, 0);

            // Pooled path: tag >= 0x100 -> bucket = tag - 0x100
            patch8(code, not_mmap, "free not mmap");
            emit8(code, 0x48); emit8(code, 0x2D); emit32(code, 0x100); // sub rax, 0x100
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xF8); emit8(code, 16); // cmp rax, 16
            emit8(code, 0x73); std::size_t bad_tag = code.size(); emit8(code, 0); // jae done
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xC6); // mov rsi, rax (bucket)
            emit8(code, 0x48); emit8(code, 0xBF); emit64(code, heap_state_va);
            // Acquire spinlock only if multi_threaded ([rdi+0x18] != 0)
            emit8(code, 0x83); emit8(code, 0x7F); emit8(code, 0x18); emit8(code, 0x00); // cmp dword [rdi+0x18], 0
            emit8(code, 0x74); std::size_t skip_flock = code.size(); emit8(code, 0);
            std::size_t spin_free = code.size();
            emit8(code, 0xB8); emit32(code, 1);
            emit8(code, 0x87); emit8(code, 0x07); // xchg [rdi], eax
            emit8(code, 0x85); emit8(code, 0xC0);
            emit8(code, 0x74); std::size_t got_flock = code.size(); emit8(code, 0);
            emit8(code, 0xF3); emit8(code, 0x90);
            emit8(code, 0xEB); emit8(code, static_cast<std::uint8_t>(checked_rel8(
                static_cast<std::int64_t>(spin_free) - static_cast<std::int64_t>(code.size() + 1), "free spin")));
            patch8(code, got_flock, "got free lock");
            patch8(code, skip_flock, "skip free lock");
            // Push r8 onto freelist[rsi]
            emit8(code, 0x48); emit8(code, 0x8B); emit8(code, 0x44); emit8(code, 0xF7); emit8(code, 0x20); // mov rax, [rdi+rsi*8+0x20]
            emit8(code, 0x49); emit8(code, 0x89); emit8(code, 0x00); // mov [r8], rax
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0x44); emit8(code, 0xF7); emit8(code, 0x20); // mov [rdi+rsi*8+0x20], r8
            emit8(code, 0xC7); emit8(code, 0x07); emit32(code, 0); // unlock

            patch8(code, jz_null, "free null");
            patch8(code, jmp_done_mmap, "free done mmap");
            patch8(code, bad_tag, "free bad tag");
            emit8(code, 0xB8); emit32(code, 1);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);
        }

        // 9b. HeapReAlloc(rcx=heap, rdx=flags, r8=ptr, r9=new_size) -> in-place / SYS_mremap / alloc+copy+free
        std::uint64_t fn_heap_realloc = addr_here();
        {
            // If ptr == 0: tail-call HeapAlloc(rcx, rdx, r9)
            emit8(code, 0x4D); emit8(code, 0x85); emit8(code, 0xC0); // test r8, r8
            emit8(code, 0x75); std::size_t non_null = code.size(); emit8(code, 0);
            emit8(code, 0x4D); emit8(code, 0x89); emit8(code, 0xC8); // mov r8, r9
            emit8(code, 0xE9); emit32(code, checked_rel32(
                static_cast<std::int64_t>(fn_heap_alloc) - static_cast<std::int64_t>(addr_here() + 4), "realloc->alloc"));
            patch8(code, non_null, "realloc non-null");

            // Save Win64 callee-saved regs: rbx, rdi, rsi, r12, r13, r14
            emit8(code, 0x53); // push rbx
            emit8(code, 0x57); // push rdi
            emit8(code, 0x56); // push rsi
            emit8(code, 0x41); emit8(code, 0x54); // push r12 (old_ptr)
            emit8(code, 0x41); emit8(code, 0x55); // push r13 (new_size)
            emit8(code, 0x41); emit8(code, 0x56); // push r14 (flags)
            emit8(code, 0x4D); emit8(code, 0x89); emit8(code, 0xC4); // mov r12, r8
            emit8(code, 0x4D); emit8(code, 0x89); emit8(code, 0xCD); // mov r13, r9
            emit8(code, 0x49); emit8(code, 0x89); emit8(code, 0xD6); // mov r14, rdx

            // Read header: rbx = old_total ([r12-32]), rax = tag ([r12-24])
            emit8(code, 0x49); emit8(code, 0x8B); emit8(code, 0x5C); emit8(code, 0x24); emit8(code, 0xE0); // mov rbx, [r12-32]
            emit8(code, 0x49); emit8(code, 0x8B); emit8(code, 0x44); emit8(code, 0x24); emit8(code, 0xE8); // mov rax, [r12-24]

            // Fast path: if new_size + 32 <= old_total, return old_ptr in-place!
            emit8(code, 0x49); emit8(code, 0x8D); emit8(code, 0x4D); emit8(code, 0x20); // lea rcx, [r13+32]
            emit8(code, 0x48); emit8(code, 0x39); emit8(code, 0xD9); // cmp rcx, rbx
            emit8(code, 0x77); std::size_t need_grow = code.size(); emit8(code, 0);
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xE0); // mov rax, r12
            emit8(code, 0xE9); std::size_t jmp_ret_inplace = code.size(); emit32(code, 0);

            patch8(code, need_grow, "realloc grow");
            // If tag == 1 (direct mmap): zero-copy SYS_mremap(25, r12-32, old_total, align_up(new_size+32, 4096), MREMAP_MAYMOVE=1)
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xF8); emit8(code, 0x01); // cmp rax, 1
            emit8(code, 0x75); std::size_t not_mmap_ra = code.size(); emit8(code, 0);
            emit8(code, 0x49); emit8(code, 0x8D); emit8(code, 0x55); emit8(code, 0x20); // lea rdx, [r13+32]
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xC2); emit32(code, 4095);
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xE2); emit32(code, 0xFFFFF000); // rdx = new_total
            emit8(code, 0x49); emit8(code, 0x8D); emit8(code, 0x7C); emit8(code, 0x24); emit8(code, 0xE0); // lea rdi, [r12-32]
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xDE); // mov rsi, rbx (old_total)
            emit8(code, 0x41); emit8(code, 0xBA); emit32(code, 1); // r10 = MREMAP_MAYMOVE
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xD3); // save new_total in rbx
            emit8(code, 0xB8); emit32(code, 25); // SYS_mremap
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x48); emit8(code, 0x3D); emit32(code, 0xFFFFF000);
            emit8(code, 0x72); std::size_t mremap_ok = code.size(); emit8(code, 0);
            emit8(code, 0x31); emit8(code, 0xC0); // return 0
            emit8(code, 0xE9); std::size_t jmp_ret_mrfail = code.size(); emit32(code, 0);
            patch8(code, mremap_ok, "mremap ok");
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x18); // [rax] = new_total
            emit8(code, 0x48); emit8(code, 0xC7); emit8(code, 0x40); emit8(code, 0x08); emit32(code, 1); // [rax+8] = 1
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC0); emit8(code, 0x20); // return rax + 32
            emit8(code, 0xE9); std::size_t jmp_ret_mremap = code.size(); emit32(code, 0);

            // Pooled grow path: alloc new_size, copy (old_total - 32) bytes, free old_ptr
            patch8(code, not_mmap_ra, "realloc pooled");
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x28); // shadow + align
            emit8(code, 0x31); emit8(code, 0xC9); // rcx = 0
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xF2); // rdx = flags
            emit8(code, 0x4D); emit8(code, 0x89); emit8(code, 0xE8); // r8 = new_size
            emit_call_local(code, static_cast<std::size_t>(fn_heap_alloc - (IMAGE_BASE + TEXT_RVA)), "realloc alloc");
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC0);
            emit8(code, 0x74); std::size_t alloc_fail = code.size(); emit8(code, 0);
            // Copy (old_total - 32) bytes: rax = new_ptr
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xC7); // rdi = new_ptr
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xE6); // rsi = old_ptr
            emit8(code, 0x48); emit8(code, 0x8D); emit8(code, 0x4B); emit8(code, 0xE0); // rcx = old_total - 32
            emit8(code, 0x50); // save new_ptr
            emit8(code, 0xF3); emit8(code, 0xA4); // rep movsb
            // Free old_ptr
            emit8(code, 0x31); emit8(code, 0xC9);
            emit8(code, 0x31); emit8(code, 0xD2);
            emit8(code, 0x4D); emit8(code, 0x89); emit8(code, 0xE0); // r8 = old_ptr
            emit_call_local(code, static_cast<std::size_t>(fn_heap_free - (IMAGE_BASE + TEXT_RVA)), "realloc free");
            emit8(code, 0x58); // restore new_ptr
            patch8(code, alloc_fail, "realloc alloc fail");
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC4); emit8(code, 0x28);

            patch32(code, jmp_ret_inplace);
            patch32(code, jmp_ret_mrfail);
            patch32(code, jmp_ret_mremap);
            emit8(code, 0x41); emit8(code, 0x5E); // pop r14
            emit8(code, 0x41); emit8(code, 0x5D); // pop r13
            emit8(code, 0x41); emit8(code, 0x5C); // pop r12
            emit8(code, 0x5E); // pop rsi
            emit8(code, 0x5F); // pop rdi
            emit8(code, 0x5B); // pop rbx
            emit8(code, 0xC3);
        }

        // 10. VirtualAlloc(rcx=addr, rdx=size, r8=type, r9=protect) -> SYS_mmap
        std::uint64_t fn_valloc = addr_here();
        {
            emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF); // rdi = addr
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xD6); // rsi = size
            emit8(code, 0xBA); emit32(code, 7); // PROT_READ|PROT_WRITE|PROT_EXEC (supports JIT & RW)
            emit8(code, 0x41); emit8(code, 0xBA); emit32(code, 0x22); // MAP_PRIVATE|MAP_ANONYMOUS
            emit8(code, 0x49); emit8(code, 0xC7); emit8(code, 0xC0); emit32(code, static_cast<std::uint32_t>(-1));
            emit8(code, 0x45); emit8(code, 0x31); emit8(code, 0xC9);
            emit8(code, 0xB8); emit32(code, 9); // SYS_mmap
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x48); emit8(code, 0x3D); emit32(code, 0xFFFFF000);
            emit8(code, 0x72); emit8(code, 0x02);
            emit8(code, 0x31); emit8(code, 0xC0);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);
        }

        // 11. VirtualFree(rcx=addr, rdx=size, r8=type) -> SYS_munmap
        std::uint64_t fn_vfree = addr_here();
        {
            emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xD2);
            emit8(code, 0x75); emit8(code, 0x05);
            emit8(code, 0xBA); emit32(code, 4096);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF); // rdi = addr
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xD6); // rsi = size
            emit8(code, 0xB8); emit32(code, 11); // SYS_munmap
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0xB8); emit32(code, 1);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);
        }

        // 12. VirtualProtect(rcx=addr, rdx=size, r8=new_prot, r9=old_prot_ptr) -> SYS_mprotect
        std::uint64_t fn_vprot = addr_here();
        {
            emit8(code, 0x57); emit8(code, 0x56);
            // Write dummy old_prot (0x40 = PAGE_EXECUTE_READWRITE) if r9 != 0
            emit8(code, 0x4D); emit8(code, 0x85); emit8(code, 0xC9);
            emit8(code, 0x74); emit8(code, 0x07);
            emit8(code, 0x41); emit8(code, 0xC7); emit8(code, 0x01); emit32(code, 0x40);
            // Page-align addr down and add offset to size
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF); // rdi = addr
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xE7); emit32(code, 0xFFFFF000); // rdi &= ~0xFFF
            emit8(code, 0x48); emit8(code, 0x29); emit8(code, 0xF9); // rcx = addr - rdi
            emit8(code, 0x48); emit8(code, 0x8D); emit8(code, 0x34); emit8(code, 0x0A); // rsi = size + offset
            emit8(code, 0xBA); emit32(code, 7); // PROT_READ|PROT_WRITE|PROT_EXEC
            emit8(code, 0xB8); emit32(code, 10); // SYS_mprotect
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0xB8); emit32(code, 1);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);
        }

        // 13. CreateFileA(rcx=path, rdx=access, r8=share, r9=sec, [rsp+0x28]=disp) -> SYS_openat(257, -100, path, flags, 0644)
        std::uint64_t fn_create_file = addr_here();
        {
            // Note: on entry, [rsp+0x28] is disp (5th arg). After push rdi; push rsi (+16), it's [rsp+0x38].
            emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCE); // rsi = path (rcx)
            emit8(code, 0x48); emit8(code, 0x8B); emit8(code, 0x44); emit8(code, 0x24); emit8(code, 0x38); // rax = disp
            // disp == 3 (OPEN_EXISTING) -> O_RDONLY (0); else O_WRONLY|O_CREAT|O_TRUNC (0x241)
            emit8(code, 0x31); emit8(code, 0xD2); // edx = 0 (O_RDONLY)
            emit8(code, 0x83); emit8(code, 0xF8); emit8(code, 0x03);
            emit8(code, 0x74); emit8(code, 0x05);
            emit8(code, 0xBA); emit32(code, 0x241); // O_WRONLY|O_CREAT|O_TRUNC
            emit8(code, 0x48); emit8(code, 0xC7); emit8(code, 0xC7); emit32(code, static_cast<std::uint32_t>(-100)); // AT_FDCWD
            emit8(code, 0x41); emit8(code, 0xBA); emit32(code, 0644); // mode = 0644
            emit8(code, 0xB8); emit32(code, 257); // SYS_openat
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC0); // test rax, rax
            emit8(code, 0x79); emit8(code, 0x07); // jns ok
            emit8(code, 0x48); emit8(code, 0xC7); emit8(code, 0xC0); emit32(code, static_cast<std::uint32_t>(-1)); // INVALID_HANDLE_VALUE
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);
        }

        // 14. GetFileSize(rcx=fd, rdx=high_ptr) -> SYS_fstat(5, fd, &st) -> st.st_size ([rsp+48])
        std::uint64_t fn_get_file_size = addr_here();
        {
            emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xEC); emit32(code, 0xA0); // 160 bytes for struct stat
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF); // rdi = fd
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE6); // rsi = rsp
            emit8(code, 0xB8); emit32(code, 5); // SYS_fstat
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC0);
            emit8(code, 0x78); std::size_t err = code.size(); emit8(code, 0);
            emit8(code, 0x48); emit8(code, 0x8B); emit8(code, 0x44); emit8(code, 0x24); emit8(code, 48); // st_size
            emit8(code, 0xEB); std::size_t ok = code.size(); emit8(code, 0);
            patch8(code, err, "fstat err");
            emit8(code, 0x48); emit8(code, 0xC7); emit8(code, 0xC0); emit32(code, static_cast<std::uint32_t>(-1));
            patch8(code, ok, "fstat ok");
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xC4); emit32(code, 0xA0);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);
        }

        // 15. ReadFile(rcx=fd, rdx=buf, r8=len, r9=bytes_read_ptr) -> SYS_read(0)
        std::uint64_t fn_read_file = addr_here();
        {
            emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF); // rdi = fd
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xD6); // rsi = buf
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xC2); // rdx = len
            emit8(code, 0x31); emit8(code, 0xC0); // SYS_read = 0
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC0);
            emit8(code, 0x78); std::size_t fail = code.size(); emit8(code, 0);
            emit8(code, 0x4D); emit8(code, 0x85); emit8(code, 0xC9);
            emit8(code, 0x74); emit8(code, 0x03);
            emit8(code, 0x41); emit8(code, 0x89); emit8(code, 0x01); // mov [r9], eax
            emit8(code, 0xB8); emit32(code, 1);
            emit8(code, 0xEB); emit8(code, 0x02);
            patch8(code, fail, "read fail");
            emit8(code, 0x31); emit8(code, 0xC0);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);
        }

        // 16. WriteFile / WriteConsoleA(rcx=fd, rdx=buf, r8=len, r9=bytes_written_ptr) -> SYS_write(1)
        std::uint64_t fn_write_file = addr_here();
        {
            emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF); // rdi = fd
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xD6); // rsi = buf
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xC2); // rdx = len
            emit8(code, 0xB8); emit32(code, 1); // SYS_write = 1
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC0);
            emit8(code, 0x78); std::size_t fail = code.size(); emit8(code, 0);
            emit8(code, 0x4D); emit8(code, 0x85); emit8(code, 0xC9);
            emit8(code, 0x74); emit8(code, 0x03);
            emit8(code, 0x41); emit8(code, 0x89); emit8(code, 0x01);
            emit8(code, 0xB8); emit32(code, 1);
            emit8(code, 0xEB); emit8(code, 0x02);
            patch8(code, fail, "write fail");
            emit8(code, 0x31); emit8(code, 0xC0);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);
        }

        // 17. CloseHandle(rcx=handle) -> if 0 <= rcx < 0x10000: SYS_close(3); else no-op
        std::uint64_t fn_close_handle = addr_here();
        {
            emit8(code, 0x57);
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xF9); emit32(code, 0x10000);
            emit8(code, 0x73); std::size_t skip = code.size(); emit8(code, 0);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF); // rdi = fd
            emit8(code, 0xB8); emit32(code, 3); // SYS_close
            emit8(code, 0x0F); emit8(code, 0x05);
            patch8(code, skip, "close non-fd");
            emit8(code, 0xB8); emit32(code, 1);
            emit8(code, 0x5F); emit8(code, 0xC3);
        }

        // 18. GetSystemInfo(rcx=sysinfo_ptr) -> SYS_sched_getaffinity(204, 0, 128, mask) -> popcnt -> [rcx+32]
        std::uint64_t fn_get_sysinfo = addr_here();
        {
            emit8(code, 0x53); emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCB); // rbx = sysinfo_ptr
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xEC); emit32(code, 0x80); // 128-byte mask
            emit8(code, 0x31); emit8(code, 0xFF); // rdi = 0 (self)
            emit8(code, 0xBE); emit32(code, 128); // rsi = 128
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE2); // rdx = rsp
            emit8(code, 0xB8); emit32(code, 204); // SYS_sched_getaffinity
            emit8(code, 0x0F); emit8(code, 0x05);
            // Count set bits across returned bytes (or default 4 on error)
            emit8(code, 0x31); emit8(code, 0xC9); // ecx = total_cpus = 0
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC0);
            emit8(code, 0x7E); std::size_t fallback = code.size(); emit8(code, 0);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE6); // rsi = rsp
            std::size_t byte_loop = code.size();
            emit8(code, 0x0F); emit8(code, 0xB6); emit8(code, 0x16); // movzx edx, byte [rsi]
            std::size_t bit_loop = code.size();
            emit8(code, 0x85); emit8(code, 0xD2);
            emit8(code, 0x74); std::size_t bit_done = code.size(); emit8(code, 0);
            emit8(code, 0xFF); emit8(code, 0xC1); // inc ecx
            emit8(code, 0x8D); emit8(code, 0x7A); emit8(code, 0xFF); // lea edi, [rdx-1]
            emit8(code, 0x21); emit8(code, 0xFA); // and edx, edi
            emit8(code, 0xEB);
            emit8(code, static_cast<std::uint8_t>(checked_rel8(
                static_cast<std::int64_t>(bit_loop) - static_cast<std::int64_t>(code.size() + 1), "bit loop")));
            patch8(code, bit_done, "bit done");
            emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6); // inc rsi
            emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC8); // dec rax
            emit8(code, 0x75);
            emit8(code, static_cast<std::uint8_t>(checked_rel8(
                static_cast<std::int64_t>(byte_loop) - static_cast<std::int64_t>(code.size() + 1), "byte loop")));
            patch8(code, fallback, "sysinfo fallback");
            emit8(code, 0x85); emit8(code, 0xC9);
            emit8(code, 0x75); emit8(code, 0x05);
            emit8(code, 0xB9); emit32(code, 1);
            emit8(code, 0x89); emit8(code, 0x4B); emit8(code, 0x20); // mov [rbx+32], ecx
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xC4); emit32(code, 0x80);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0x5B); emit8(code, 0xC3);
        }

        // 19. CreateEventA(rcx=sec, rdx=manual_reset, r8=init_state, r9=name) -> 16-byte event {state, manual_reset}
        std::uint64_t fn_create_event = addr_here();
        {
            emit8(code, 0x53); emit8(code, 0x56);
            emit8(code, 0x89); emit8(code, 0xD3); // ebx = manual_reset
            emit8(code, 0x44); emit8(code, 0x89); emit8(code, 0xC6); // esi = init_state
            emit8(code, 0x41); emit8(code, 0xB8); emit32(code, 16); // r8 = 16
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x28);
            emit_call_local(code, static_cast<std::size_t>(fn_heap_alloc - (IMAGE_BASE + TEXT_RVA)), "event alloc");
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC4); emit8(code, 0x28);
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC0);
            emit8(code, 0x74); emit8(code, 0x05);
            emit8(code, 0x89); emit8(code, 0x30); // [rax+0] = init_state
            emit8(code, 0x89); emit8(code, 0x58); emit8(code, 0x04); // [rax+4] = manual_reset
            emit8(code, 0x5E); emit8(code, 0x5B); emit8(code, 0xC3);
        }

        // 20. SetEvent(rcx=evt_ptr) -> state = 1; SYS_futex(202, rcx, FUTEX_WAKE=1, 0x7FFFFFFF)
        std::uint64_t fn_set_event = addr_here();
        {
            emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC9);
            emit8(code, 0x74); std::size_t jz_null = code.size(); emit8(code, 0);
            emit8(code, 0xB8); emit32(code, 1);
            emit8(code, 0x87); emit8(code, 0x01); // xchg [rcx], eax (full barrier)
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF); // rdi = evt_ptr
            emit8(code, 0xBE); emit32(code, 1); // FUTEX_WAKE
            emit8(code, 0xBA); emit32(code, 0x7FFFFFFF);
            emit8(code, 0xB8); emit32(code, 202); // SYS_futex
            emit8(code, 0x0F); emit8(code, 0x05);
            patch8(code, jz_null, "set_event null");
            emit8(code, 0xB8); emit32(code, 1);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);
        }

        // 21. WaitForSingleObject(rcx=handle, rdx=timeout_ms) -> futex wait on [rcx] != 0
        std::uint64_t fn_wait_single = addr_here();
        {
            emit8(code, 0x53); emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCB); // rbx = handle
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xDB);
            emit8(code, 0x74); std::size_t jz_null = code.size(); emit8(code, 0);
            std::size_t wait_loop = code.size();
            emit8(code, 0x8B); emit8(code, 0x03); // mov eax, [rbx]
            emit8(code, 0x85); emit8(code, 0xC0);
            emit8(code, 0x74); std::size_t do_sleep = code.size(); emit8(code, 0);
            // If manual_reset == 0 ([rbx+4] == 0), atomically reset 1 -> 0
            emit8(code, 0x83); emit8(code, 0x7B); emit8(code, 0x04); emit8(code, 0x00);
            emit8(code, 0x75); std::size_t done_manual = code.size(); emit8(code, 0);
            emit8(code, 0x31); emit8(code, 0xC9); // ecx = 0
            emit8(code, 0xF0); emit8(code, 0x0F); emit8(code, 0xB1); emit8(code, 0x0B); // lock cmpxchg [rbx], ecx
            emit8(code, 0x75);
            emit8(code, static_cast<std::uint8_t>(checked_rel8(
                static_cast<std::int64_t>(wait_loop) - static_cast<std::int64_t>(code.size() + 1), "wait retry")));
            emit8(code, 0xEB); std::size_t done_auto = code.size(); emit8(code, 0);

            patch8(code, do_sleep, "futex wait");
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xDF); // rdi = rbx
            emit8(code, 0x31); emit8(code, 0xF6); // rsi = FUTEX_WAIT (0)
            emit8(code, 0x31); emit8(code, 0xD2); // rdx = 0 (expected val)
            emit8(code, 0x45); emit8(code, 0x31); emit8(code, 0xD2); // r10 = NULL (infinite)
            emit8(code, 0xB8); emit32(code, 202); // SYS_futex
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0xEB);
            emit8(code, static_cast<std::uint8_t>(checked_rel8(
                static_cast<std::int64_t>(wait_loop) - static_cast<std::int64_t>(code.size() + 1), "wait loop")));

            patch8(code, jz_null, "wait null");
            patch8(code, done_manual, "wait manual");
            patch8(code, done_auto, "wait auto");
            emit8(code, 0x31); emit8(code, 0xC0); // WAIT_OBJECT_0 = 0
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0x5B); emit8(code, 0xC3);
        }

        // 22. WaitForMultipleObjects(rcx=count, rdx=handles_arr, r8=wait_all, r9=timeout)
        std::uint64_t fn_wait_multi = addr_here();
        {
            emit8(code, 0x53); emit8(code, 0x56); emit8(code, 0x57);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCB); // rbx = count
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xD6); // rsi = handles_arr
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x20);
            std::size_t loop = code.size();
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xDB);
            emit8(code, 0x74); std::size_t done = code.size(); emit8(code, 0);
            emit8(code, 0x48); emit8(code, 0x8B); emit8(code, 0x0E); // rcx = *rsi
            emit8(code, 0xBA); emit32(code, 0xFFFFFFFF);
            emit_call_local(code, static_cast<std::size_t>(fn_wait_single - (IMAGE_BASE + TEXT_RVA)), "wait multi");
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC6); emit8(code, 0x08);
            emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xCB);
            emit8(code, 0xEB);
            emit8(code, static_cast<std::uint8_t>(checked_rel8(
                static_cast<std::int64_t>(loop) - static_cast<std::int64_t>(code.size() + 1), "wait multi loop")));
            patch8(code, done, "wait multi done");
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC4); emit8(code, 0x20);
            emit8(code, 0x31); emit8(code, 0xC0);
            emit8(code, 0x5F); emit8(code, 0x5E); emit8(code, 0x5B); emit8(code, 0xC3);
        }

        // 23. CreateThread(rcx=sec, rdx=stack, r8=start_fn, r9=param) -> SYS_clone(56)
        std::uint64_t fn_create_thread = addr_here();
        {
            emit8(code, 0x53); emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xC3); // rbx = start_fn (r8)
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xCE); // rsi = param (r9)
            // mmap 1MB stack
            emit8(code, 0x56); // save param
            emit8(code, 0x31); emit8(code, 0xFF); // rdi = 0
            emit8(code, 0xBE); emit32(code, 1024 * 1024); // rsi = 1MB
            emit8(code, 0xBA); emit32(code, 3); // PROT_READ|PROT_WRITE
            emit8(code, 0x41); emit8(code, 0xBA); emit32(code, 0x22); // MAP_PRIVATE|MAP_ANONYMOUS
            emit8(code, 0x49); emit8(code, 0xC7); emit8(code, 0xC0); emit32(code, static_cast<std::uint32_t>(-1));
            emit8(code, 0x45); emit8(code, 0x31); emit8(code, 0xC9);
            emit8(code, 0xB8); emit32(code, 9); // SYS_mmap
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x5E); // restore rsi = param
            // tcb = stack_base + 1MB - 64 (16-byte aligned)
            emit8(code, 0x48); emit8(code, 0x05); emit32(code, 1024 * 1024 - 64); // rax = tcb
            emit8(code, 0xC7); emit8(code, 0x00); emit32(code, 0); // [tcb+0] = done_futex = 0
            emit8(code, 0xC7); emit8(code, 0x40); emit8(code, 0x04); emit32(code, 1); // [tcb+4] = manual_reset = 1
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x58); emit8(code, 0x08); // [tcb+8] = start_fn
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x70); emit8(code, 0x10); // [tcb+16] = param
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xC3); // rbx = tcb

            // Mark heap allocator multi-threaded before spawning worker
            {
                std::uint64_t mt_flag_va = IMAGE_BASE + data_rva + HEAP_STATE_OFFSET + 0x18;
                emit8(code, 0x48); emit8(code, 0xB8); emit64(code, mt_flag_va); // mov rax, mt_flag_va
                emit8(code, 0xC7); emit8(code, 0x00); emit32(code, 1); // mov dword [rax], 1
            }
            // SYS_clone(CLONE_VM|CLONE_FS|CLONE_FILES|CLONE_SIGHAND|CLONE_THREAD = 0x10F00, child_stack=tcb, 0, 0, 0)
            emit8(code, 0xBF); emit32(code, 0x00010F00);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xDE); // rsi = tcb
            emit8(code, 0x31); emit8(code, 0xD2);
            emit8(code, 0x45); emit8(code, 0x31); emit8(code, 0xD2);
            emit8(code, 0x45); emit8(code, 0x31); emit8(code, 0xC0);
            emit8(code, 0xB8); emit32(code, 56); // SYS_clone
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC0);
            emit8(code, 0x74); std::size_t is_child = code.size(); emit8(code, 0);
            // Parent: return tcb (rbx)
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xD8);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0x5B); emit8(code, 0xC3);

            // Child: rsp == tcb! Call start_fn(param), signal done_futex, SYS_exit(60)
            patch8(code, is_child, "clone child");
            emit8(code, 0x48); emit8(code, 0x8B); emit8(code, 0x4C); emit8(code, 0x24); emit8(code, 0x10); // rcx = param
            emit8(code, 0x48); emit8(code, 0x8B); emit8(code, 0x44); emit8(code, 0x24); emit8(code, 0x08); // rax = start_fn
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x28); // shadow + align
            emit8(code, 0xFF); emit8(code, 0xD0); // call rax
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC4); emit8(code, 0x28);
            emit8(code, 0xB8); emit32(code, 1);
            emit8(code, 0x87); emit8(code, 0x04); emit8(code, 0x24); // xchg [rsp], eax (done=1)
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE7); // rdi = tcb
            emit8(code, 0xBE); emit32(code, 1); // FUTEX_WAKE
            emit8(code, 0xBA); emit32(code, 0x7FFFFFFF);
            emit8(code, 0xB8); emit32(code, 202); // SYS_futex
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x31); emit8(code, 0xFF);
            emit8(code, 0xB8); emit32(code, 60); // SYS_exit (thread only!)
            emit8(code, 0x0F); emit8(code, 0x05);
        }

        // 24. AddVectoredExceptionHandler -> installs Linux signal handlers
        std::uint64_t fn_add_veh = addr_here();
        emit_install_signal_handlers(code);

        // 25. RaiseException(rcx=code) -> triggers SIGSEGV via null read (caught by healing handler)
        std::uint64_t fn_raise_ex = addr_here();
        emit8(code, 0x31); emit8(code, 0xC0); // xor eax, eax
        emit8(code, 0x8B); emit8(code, 0x00); // mov eax, [rax] (SIGSEGV)
        emit8(code, 0xC3);

        // 26. GetCurrentThreadId() -> SYS_gettid(186)
        std::uint64_t fn_get_tid = addr_here();
        emit8(code, 0xB8); emit32(code, 186); // SYS_gettid
        emit8(code, 0x0F); emit8(code, 0x05);
        emit8(code, 0xC3);

        // 27. LocalAlloc(rcx=flags, rdx=bytes) -> HeapAlloc(1, 8, rdx)
        std::uint64_t fn_local_alloc = addr_here();
        emit8(code, 0x49); emit8(code, 0x89); emit8(code, 0xD0); // mov r8, rdx
        emit8(code, 0xBA); emit32(code, 8);                      // mov edx, HEAP_ZERO_MEMORY
        emit8(code, 0xB9); emit32(code, 1);                      // mov ecx, 1
        {
            std::int32_t rel = checked_rel32(
                static_cast<std::int64_t>(fn_heap_alloc) - static_cast<std::int64_t>(addr_here() + 5), "local alloc jmp");
            emit8(code, 0xE9); emit32(code, static_cast<std::uint32_t>(rel));
        }

        // 28. LocalFree(rcx=ptr) -> HeapFree(1, 0, rcx); return 0
        std::uint64_t fn_local_free = addr_here();
        emit8(code, 0x49); emit8(code, 0x89); emit8(code, 0xC8); // mov r8, rcx
        emit8(code, 0x31); emit8(code, 0xD2);                    // xor edx, edx
        emit8(code, 0xB9); emit32(code, 1);                      // mov ecx, 1
        {
            std::int32_t rel = checked_rel32(
                static_cast<std::int64_t>(fn_heap_free) - static_cast<std::int64_t>(addr_here() + 5), "local free call");
            emit8(code, 0xE8); emit32(code, static_cast<std::uint32_t>(rel));
        }
        emit8(code, 0x31); emit8(code, 0xC0); // return 0 (NULL = success for LocalFree)
        emit8(code, 0xC3);

        // 29. GetProcAddress(rcx=module, rdx=name) -> resolves standard Win32 compat shims
        std::uint64_t fn_get_proc = addr_here();
        {
            // Compare null-terminated rdx against known kernel32 function names
            emit8(code, 0x57); emit8(code, 0x56); // push rdi; push rsi
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xD2); // test rdx, rdx
            emit8(code, 0x0F); emit8(code, 0x84); std::size_t jz_null = code.size(); emit32(code, 0);

            struct CompatEntry { const char* name; std::uint64_t target; };
            std::array<CompatEntry, 14> compat_entries{{
                {"GetTickCount",          fn_tick},
                {"GetTickCount64",        fn_tick},
                {"GetCurrentThreadId",    fn_get_tid},
                {"GetCurrentProcessId",   fn_getpid},
                {"GetProcAddress",        fn_get_proc},
                {"LocalAlloc",            fn_local_alloc},
                {"LocalFree",             fn_local_free},
                {"SetThreadAffinityMask", stub_ret1},
                {"Sleep",                 fn_sleep},
                {"GetProcessHeap",        stub_ret1},
                {"HeapAlloc",             fn_heap_alloc},
                {"HeapFree",              fn_heap_free},
                {"HeapReAlloc",           fn_heap_realloc},
                {"VirtualAlloc",          fn_valloc},
            }};

            std::vector<std::size_t> matched_jmps;
            for (const auto& entry : compat_entries) {
                std::size_t nlen = std::strlen(entry.name) + 1;
                // call $+5+nlen; db name,0; pop rsi
                emit8(code, 0xE8); emit32(code, static_cast<std::uint32_t>(nlen));
                for (std::size_t i = 0; i < nlen; ++i) {
                    emit8(code, static_cast<std::uint8_t>(entry.name[i]));
                }
                emit8(code, 0x5E); // pop rsi
                emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xD7); // mov rdi, rdx
                // strcmp loop
                std::size_t cmp_loop = code.size();
                emit8(code, 0x8A); emit8(code, 0x06); // mov al, [rsi]
                emit8(code, 0x3A); emit8(code, 0x07); // cmp al, [rdi]
                emit8(code, 0x75); std::size_t neq = code.size(); emit8(code, 0);
                emit8(code, 0x84); emit8(code, 0xC0); // test al, al
                emit8(code, 0x74); std::size_t eq_done = code.size(); emit8(code, 0);
                emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6); // inc rsi
                emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC7); // inc rdi
                emit8(code, 0xEB); emit8(code, static_cast<std::uint8_t>(checked_rel8(
                    static_cast<std::int64_t>(cmp_loop) - static_cast<std::int64_t>(code.size() + 1), "strcmp loop")));
                patch8(code, eq_done, "strcmp eq");
                emit8(code, 0x48); emit8(code, 0xB8); emit64(code, entry.target); // mov rax, target
                emit8(code, 0xE9); matched_jmps.push_back(code.size()); emit32(code, 0);
                patch8(code, neq, "strcmp neq");
            }

            patch32(code, jz_null);
            emit8(code, 0x31); emit8(code, 0xC0); // xor eax, eax (not found)
            for (auto j : matched_jmps) patch32(code, j);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);
        }

        // Populate all 32 slots
        shim_addrs.fill(stub_ret0);
        shim_addrs[iat_idx::CreateThread] = fn_create_thread;
        shim_addrs[iat_idx::AllocConsole] = stub_ret1;
        shim_addrs[iat_idx::SetConsoleTitleA] = stub_ret1;
        shim_addrs[iat_idx::GetStdHandle] = fn_getstd;
        shim_addrs[iat_idx::WriteConsoleA] = fn_write_file;
        shim_addrs[iat_idx::Sleep] = fn_sleep;
        shim_addrs[iat_idx::GetTickCount64] = fn_tick;
        shim_addrs[iat_idx::GetProcessHeap] = stub_ret1;
        shim_addrs[iat_idx::HeapAlloc] = fn_heap_alloc;
        shim_addrs[iat_idx::HeapFree] = fn_heap_free;
        shim_addrs[iat_idx::VirtualProtect] = fn_vprot;
        shim_addrs[iat_idx::VirtualAlloc] = fn_valloc;
        shim_addrs[iat_idx::VirtualFree] = fn_vfree;
        shim_addrs[iat_idx::GetModuleHandleA] = stub_ret1;
        shim_addrs[iat_idx::LoadLibraryA] = stub_ret1;
        shim_addrs[iat_idx::GetProcAddress] = fn_get_proc;
        shim_addrs[iat_idx::AddVectoredExceptionHandler] = fn_add_veh;
        shim_addrs[iat_idx::RaiseException] = fn_raise_ex;
        shim_addrs[iat_idx::ReadConsoleA] = fn_read_file;
        shim_addrs[iat_idx::ExitProcess] = fn_exit;
        shim_addrs[iat_idx::SetConsoleMode] = stub_ret1;
        shim_addrs[iat_idx::WaitForSingleObject] = fn_wait_single;
        shim_addrs[iat_idx::WaitForMultipleObjects] = fn_wait_multi;
        shim_addrs[iat_idx::GetSystemInfo] = fn_get_sysinfo;
        shim_addrs[iat_idx::CloseHandle] = fn_close_handle;
        shim_addrs[iat_idx::CreateFileA] = fn_create_file;
        shim_addrs[iat_idx::ReadFile] = fn_read_file;
        shim_addrs[iat_idx::WriteFile] = fn_write_file;
        shim_addrs[iat_idx::GetFileSize] = fn_get_file_size;
        shim_addrs[iat_idx::GetCurrentProcessId] = fn_getpid;
        shim_addrs[iat_idx::CreateEventA] = fn_create_event;
        shim_addrs[iat_idx::SetEvent] = fn_set_event;
    }

    std::vector<std::uint8_t> build_code(
        const std::vector<std::uint8_t>& user_code,
        std::size_t main_offset,
        std::size_t data_rva,
        std::size_t srcmap_rva,
        std::size_t src_rva,
        ast::HealingMode healing_mode,
        const Layout& layout,
        std::array<std::uint64_t, iat_idx::Count>& shim_addrs
    ) {
        std::vector<std::uint8_t> code;
        std::size_t user_code_offset = layout.startup_code_size;

        // === _start (0x00 .. ENTRY_SIZE) ===
        // On Linux x86-64, _start enters with RSP 16-byte aligned.
        // Push rbp -> RSP is 8 mod 16; sub rsp, 0x28 -> RSP is 0 mod 16 before CALL!
        emit8(code, 0x55);                                                 // push rbp
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE5);           // mov rbp, rsp
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x28); // sub rsp, 0x28

        if (healing_mode != ast::HealingMode::Off) {
            // call [rip + AddVectoredExceptionHandler slot in .data]
            std::size_t rip_rva = TEXT_RVA + code.size() + 6;
            std::size_t veh_iat = data_rva + iat::AddVectoredExceptionHandler;
            std::int32_t veh_rel = checked_rel32(
                static_cast<std::int64_t>(veh_iat) - static_cast<std::int64_t>(rip_rva),
                "ELF install signal handler");
            emit8(code, 0xFF); emit8(code, 0x15);
            emit32(code, static_cast<std::uint32_t>(veh_rel));
        }

        // call main
        emit_call_local(code, user_code_offset + main_offset, "ELF main call");

        // exit_group(al)
        emit8(code, 0x0F); emit8(code, 0xB6); emit8(code, 0xF8); // movzx edi, al
        emit8(code, 0xB8); emit32(code, 231);                     // mov eax, 231 (SYS_exit_group)
        emit8(code, 0x0F); emit8(code, 0x05);                     // syscall
        emit8(code, 0xCC);
        if (code.size() > ENTRY_SIZE) fail_slot_overflow("ELF _start", code.size(), ENTRY_SIZE);
        while (code.size() < PRINT_OFFSET) emit8(code, 0xCC);

        // === print_impl ===
        std::size_t print_start = code.size();
        build_print_impl(code);
        if (code.size() - print_start > PRINT_SIZE) fail_slot_overflow("ELF print_impl", code.size() - print_start, PRINT_SIZE);
        while (code.size() < SET_TITLE_OFFSET) emit8(code, 0xCC);

        // === set_title_impl ===
        emit8(code, 0xC3);
        while (code.size() < ALLOC_CONSOLE_OFFSET) emit8(code, 0xCC);

        // === alloc_console_impl ===
        emit8(code, 0xB8); emit32(code, 1); emit8(code, 0xC3);
        while (code.size() < PRINT_HEX_OFFSET) emit8(code, 0xCC);

        // === print_hex_impl ===
        std::size_t hex_start = code.size();
        build_print_hex_impl(code);
        if (code.size() - hex_start > PRINT_HEX_SIZE) fail_slot_overflow("ELF print_hex_impl", code.size() - hex_start, PRINT_HEX_SIZE);
        while (code.size() < CRASH_HANDLER_OFFSET) emit8(code, 0xCC);

        // === crash handler (Linux signal handler + auto-healing) ===
        std::size_t crash_start = code.size();
        if (healing_mode != ast::HealingMode::Off) {
            build_crash_handler(code, user_code_offset, user_code.size(), srcmap_rva, src_rva, data_rva, healing_mode);
        } else {
            // Release mode minimal stub
            emit8(code, 0xEB); emit8(code, 0x07);
            emit8(code, 0xB8); emit32(code, 15);
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0xB8); emit32(code, 231);
            emit8(code, 0x0F); emit8(code, 0x05);
        }
        if (code.size() - crash_start > layout.crash_handler_size) {
            fail_slot_overflow("ELF crash_handler", code.size() - crash_start, layout.crash_handler_size);
        }
        while (code.size() < layout.rt_shims_offset) emit8(code, 0xCC);

        // === Linux syscall runtime shims ===
        std::size_t shims_start = code.size();
        build_runtime_shims(code, data_rva, shim_addrs);
        if (code.size() - shims_start > layout.rt_shims_size) {
            fail_slot_overflow("ELF runtime shims", code.size() - shims_start, layout.rt_shims_size);
        }
        while (code.size() < user_code_offset) emit8(code, 0xCC);

        // === user code ===
        code.insert(code.end(), user_code.begin(), user_code.end());
        return code;
    }
};

} // namespace sable::elf

#endif // SABLE_BACKEND_LINUX
