// elf - native linux x86-64 elf64 executable generator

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

// elf64 binary structures (portable across windows & linux hosts)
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

#pragma pack(push, 1)
struct Elf64_Dyn {
    std::int64_t  d_tag;
    std::uint64_t d_val;
};

struct Elf64_Sym {
    std::uint32_t st_name;
    std::uint8_t  st_info;
    std::uint8_t  st_other;
    std::uint16_t st_shndx;
    std::uint64_t st_value;
    std::uint64_t st_size;
};

struct Elf64_Rela {
    std::uint64_t r_offset;
    std::uint64_t r_info;
    std::int64_t  r_addend;
};
#pragma pack(pop)

static_assert(sizeof(Elf64_Dyn) == 16);
static_assert(sizeof(Elf64_Sym) == 24);
static_assert(sizeof(Elf64_Rela) == 24);

constexpr std::uint16_t ET_EXEC = 2;
constexpr std::uint16_t EM_X86_64 = 62;
constexpr std::uint32_t PT_LOAD = 1;
constexpr std::uint32_t PT_DYNAMIC = 2;
constexpr std::uint32_t PT_INTERP = 3;
constexpr std::uint32_t PF_X = 1;
constexpr std::uint32_t PF_W = 2;
constexpr std::uint32_t PF_R = 4;

constexpr std::int64_t DT_NULL = 0;
constexpr std::int64_t DT_NEEDED = 1;
constexpr std::int64_t DT_HASH = 4;
constexpr std::int64_t DT_STRTAB = 5;
constexpr std::int64_t DT_SYMTAB = 6;
constexpr std::int64_t DT_RELA = 7;
constexpr std::int64_t DT_RELASZ = 8;
constexpr std::int64_t DT_RELAENT = 9;
constexpr std::int64_t DT_STRSZ = 10;
constexpr std::int64_t DT_SYMENT = 11;
constexpr std::int64_t DT_BIND_NOW = 24;
constexpr std::int64_t DT_FLAGS = 30;
constexpr std::uint64_t DF_BIND_NOW = 0x8;
constexpr std::uint64_t R_X86_64_GLOB_DAT = 6;

struct GenerateConfig {
    std::vector<std::uint8_t> code;
    std::size_t main_offset = 0;
    std::vector<IatFixup> iat_fixups;
    std::string debug_source;
    std::vector<LineMapEntry> line_map;
    ast::HealingMode healing_mode = ast::HealingMode::Off;
    bool writable_text = false;
    // disp32 sites in `code` referencing the global/pfor slots; repointed
    // into this image's data segment so .text stays PF_R|PF_X only
    std::vector<std::size_t> global_slot_fixups;
    std::vector<std::size_t> pfor_pool_slot_fixups;
    std::vector<std::size_t> pfor_lock_slot_fixups;
    std::vector<std::size_t> substr_cache_slot_fixups;
};

class ElfImageGenerator {
public:
    static constexpr std::uint64_t IMAGE_BASE = 0x400000ULL;
    static constexpr std::size_t PAGE_ALIGN = 0x1000;
    static constexpr std::size_t INTERP_RVA = 0x1C0;
    static constexpr std::size_t TEXT_RVA = 0x200;
    static constexpr const char* INTERP_PATH = "/lib64/ld-linux-x86-64.so.2";

    // startup routine slots match startup_layout::ELF_*
    static constexpr std::size_t ENTRY_SIZE = startup_layout::ELF_ENTRY_SIZE;
    static constexpr std::size_t PRINT_OFFSET = startup_layout::ELF_PRINT_OFFSET;
    static constexpr std::size_t PRINT_SIZE = startup_layout::ELF_PRINT_SIZE;
    static constexpr std::size_t SET_TITLE_OFFSET = startup_layout::ELF_SET_TITLE_OFFSET;
    static constexpr std::size_t SET_TITLE_SIZE = startup_layout::ELF_SET_TITLE_SIZE;
    static constexpr std::size_t ALLOC_CONSOLE_OFFSET = startup_layout::ELF_ALLOC_CONSOLE_OFFSET;
    static constexpr std::size_t ALLOC_CONSOLE_SIZE = startup_layout::ELF_ALLOC_CONSOLE_SIZE;
    static constexpr std::size_t PRINT_HEX_OFFSET = startup_layout::ELF_PRINT_HEX_OFFSET;
    static constexpr std::size_t PRINT_HEX_SIZE = startup_layout::ELF_PRINT_HEX_SIZE;
    static constexpr std::size_t CRASH_HANDLER_OFFSET = startup_layout::ELF_CRASH_HANDLER_OFFSET;

    static constexpr std::size_t CRASH_HANDLER_SIZE_DEBUG = 0x1000;
    static constexpr std::size_t CRASH_HANDLER_SIZE_RELEASE = 0x10;

    // .data layout:
    // [0x000..] iat_idx::Count x 8-byte function pointers (linux runtime shims);
    // the regions below must sit AFTER the table -- when the IAT grew past
    // 32 entries the heap state at 0x100 overlapped shim slots 32..34
    // [IAT..IAT+0x1f] heap allocator state (lock, cur, end, reserved)
    // [heap+0x20..] 16-bucket power-of-two segregated free-list heads (32b..1mb)
    // [after buckets] crash handler state (freeze latch, active flag)
    static constexpr std::size_t IAT_TABLE_SIZE = iat_idx::Count * 8;
    static constexpr std::size_t HEAP_STATE_OFFSET = IAT_TABLE_SIZE;
    static constexpr std::size_t CRASH_STATE_OFFSET = HEAP_STATE_OFFSET + 0x20 + 16 * 8;
    static constexpr std::size_t DATA_BASE_SIZE = CRASH_STATE_OFFSET + 0x10;
    // codegen slots relocated here from the code stream (8 bytes each)
    static constexpr std::size_t GLOBAL_SLOT_OFFSET = DATA_BASE_SIZE;
    static constexpr std::size_t PFOR_POOL_SLOT_OFFSET = GLOBAL_SLOT_OFFSET + 8;
    static constexpr std::size_t PFOR_LOCK_SLOT_OFFSET = PFOR_POOL_SLOT_OFFSET + 8;
    // 24-byte string_substring length cache block {ptr,len,tail}
    static constexpr std::size_t SUBSTR_CACHE_SLOT_OFFSET = PFOR_LOCK_SLOT_OFFSET + 8;
    static constexpr std::size_t DATA_SLOTS_END = SUBSTR_CACHE_SLOT_OFFSET + 24;
    // Dynamic linker GOT slots populated by ld-linux-x86-64.so.2 via R_X86_64_GLOB_DAT
    static constexpr std::size_t DYN_GOT_OFFSET = DATA_SLOTS_END;
    static constexpr std::size_t GOT_LIBC_START_MAIN = DYN_GOT_OFFSET + 0;
    static constexpr std::size_t GOT_DLOPEN          = DYN_GOT_OFFSET + 8;
    static constexpr std::size_t GOT_DLSYM           = DYN_GOT_OFFSET + 16;
    static constexpr std::size_t GOT_DLCLOSE         = DYN_GOT_OFFSET + 24;
    static constexpr std::size_t GOT_DLERROR         = DYN_GOT_OFFSET + 32;
    // RWX trampoline bump-allocator state {cur_ptr, end_ptr}
    static constexpr std::size_t THUNK_POOL_OFFSET   = DYN_GOT_OFFSET + 40;
    static constexpr std::size_t DYN_DATA_BASE_END   = THUNK_POOL_OFFSET + 16;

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
        // the sizing pass uses placeholder addresses in fixed-width relocations
        static const std::size_t shims_size = [] {
            std::vector<std::uint8_t> code;
            std::array<std::uint64_t, iat_idx::Count> addresses{};
            ElfImageGenerator{}.build_runtime_shims(code, 0x10000, addresses);
            return code.size();
        }();
        layout.rt_shims_size = shims_size;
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
        std::size_t data_file_off = align_up(TEXT_RVA + estimated_text_size, 16);
        // keep (data_file_off % PAGE_ALIGN) == (data_rva % PAGE_ALIGN) on a separate RW page
        std::size_t data_rva = data_file_off + PAGE_ALIGN;

        const std::size_t src_size = has_debug ? cfg.debug_source.size() + 1 : 0;
        const std::size_t srcmap_size = has_linemap ? (cfg.line_map.size() * 8 + 4) : 0;
        std::size_t src_rva = has_debug ? align_up(data_rva + PAGE_ALIGN, PAGE_ALIGN) : 0;
        std::size_t srcmap_rva = has_linemap ? (src_rva + align_up(src_size, PAGE_ALIGN)) : 0;

        // patch iat fixups in user_code to point into .data[iat_offset]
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

        // repoint codegen slot references (globals base, pfor pool/lock) into
        // .data; the in-stream slot bytes remain as dead padding behind their
        // jmp-over, so the text segment below never needs PF_W
        auto patch_slot_sites = [&](const std::vector<std::size_t>& sites, std::size_t data_offset, const char* label) {
            const std::uint64_t target_rva = data_rva + data_offset;
            for (std::size_t site : sites) {
                if (site + 4 > user_code.size()) {
                    throw std::logic_error(std::format("{} patch site extends past generated user code", label));
                }
                const std::size_t code_rva = TEXT_RVA + user_code_offset + site + 4;
                const std::int32_t disp = checked_rel32(
                    static_cast<std::int64_t>(target_rva) - static_cast<std::int64_t>(code_rva), label);
                user_code[site + 0] = static_cast<std::uint8_t>(disp & 0xFF);
                user_code[site + 1] = static_cast<std::uint8_t>((disp >> 8) & 0xFF);
                user_code[site + 2] = static_cast<std::uint8_t>((disp >> 16) & 0xFF);
                user_code[site + 3] = static_cast<std::uint8_t>((disp >> 24) & 0xFF);
            }
        };
        patch_slot_sites(cfg.global_slot_fixups, GLOBAL_SLOT_OFFSET, "ELF global slot fixup");
        patch_slot_sites(cfg.pfor_pool_slot_fixups, PFOR_POOL_SLOT_OFFSET, "ELF pfor pool slot fixup");
        patch_slot_sites(cfg.pfor_lock_slot_fixups, PFOR_LOCK_SLOT_OFFSET, "ELF pfor lock slot fixup");
        patch_slot_sites(cfg.substr_cache_slot_fixups, SUBSTR_CACHE_SLOT_OFFSET, "ELF substr cache slot fixup");

        // build .text (entry + print + print_hex + crash handler + linux runtime shims + user_code)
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

        if (TEXT_RVA + text.size() > data_file_off) {
            throw std::overflow_error("ELF .text exceeded planned offset");
        }

        // build .data (IAT shim table + runtime state + relocated slots + GOT + dynamic linking tables)
        std::vector<std::uint8_t> data(DYN_DATA_BASE_END, 0);
        for (std::size_t i = 0; i < iat_idx::Count; ++i) {
            std::uint64_t addr = shim_addrs[i];
            std::memcpy(data.data() + i * 8, &addr, 8);
        }

        // Dynamic linking metadata appended into .data for libc.so.6 (__libc_start_main, dlopen, dlsym, dlclose, dlerror)
        auto append_data = [&](const void* ptr, std::size_t sz) {
            const auto* b = static_cast<const std::uint8_t*>(ptr);
            data.insert(data.end(), b, b + sz);
        };
        auto align_data = [&](std::size_t a) {
            std::size_t aligned = align_up(data.size(), a);
            if (aligned > data.size()) data.resize(aligned, 0);
        };

        // .dynstr
        align_data(8);
        std::size_t dynstr_off = data.size();
        auto add_dynstr = [&](const char* s) -> std::uint32_t {
            std::uint32_t off = static_cast<std::uint32_t>(data.size() - dynstr_off);
            append_data(s, std::strlen(s) + 1);
            return off;
        };
        add_dynstr(""); // offset 0 = empty string
        std::uint32_t str_libc      = add_dynstr("libc.so.6");
        std::uint32_t str_startmain = add_dynstr("__libc_start_main");
        std::uint32_t str_dlopen    = add_dynstr("dlopen");
        std::uint32_t str_dlsym     = add_dynstr("dlsym");
        std::uint32_t str_dlclose   = add_dynstr("dlclose");
        std::uint32_t str_dlerror   = add_dynstr("dlerror");
        std::size_t dynstr_sz = data.size() - dynstr_off;

        // .dynsym (null + 5 imported global functions)
        align_data(8);
        std::size_t dynsym_off = data.size();
        auto add_sym = [&](std::uint32_t name_off, std::uint8_t info) {
            Elf64_Sym sym{};
            sym.st_name = name_off;
            sym.st_info = info;
            append_data(&sym, sizeof(sym));
        };
        add_sym(0, 0);              // 0: STN_UNDEF
        add_sym(str_startmain, 0x12); // 1: STB_GLOBAL | STT_FUNC
        add_sym(str_dlopen,    0x12); // 2
        add_sym(str_dlsym,     0x12); // 3
        add_sym(str_dlclose,   0x12); // 4
        add_sym(str_dlerror,   0x12); // 5

        // .hash (minimal SysV hash: nbucket=1, nchain=6, all zero)
        align_data(8);
        std::size_t hash_off = data.size();
        std::uint32_t hash_tbl[9] = { 1, 6, 0, 0, 0, 0, 0, 0, 0 };
        append_data(hash_tbl, sizeof(hash_tbl));

        // .rela.dyn (5 R_X86_64_GLOB_DAT entries -> GOT slots in .data)
        align_data(8);
        std::size_t rela_off = data.size();
        for (std::uint64_t sym_idx = 1; sym_idx <= 5; ++sym_idx) {
            Elf64_Rela rela{};
            rela.r_offset = IMAGE_BASE + data_rva + DYN_GOT_OFFSET + (sym_idx - 1) * 8;
            rela.r_info   = (sym_idx << 32) | R_X86_64_GLOB_DAT;
            rela.r_addend = 0;
            append_data(&rela, sizeof(rela));
        }
        std::size_t rela_sz = data.size() - rela_off;

        // .dynamic
        align_data(8);
        std::size_t dynamic_off = data.size();
        auto add_dyn = [&](std::int64_t tag, std::uint64_t val) {
            Elf64_Dyn d{ tag, val };
            append_data(&d, sizeof(d));
        };
        add_dyn(DT_NEEDED,   str_libc);
        add_dyn(DT_HASH,     IMAGE_BASE + data_rva + hash_off);
        add_dyn(DT_STRTAB,   IMAGE_BASE + data_rva + dynstr_off);
        add_dyn(DT_SYMTAB,   IMAGE_BASE + data_rva + dynsym_off);
        add_dyn(DT_STRSZ,    dynstr_sz);
        add_dyn(DT_SYMENT,   sizeof(Elf64_Sym));
        add_dyn(DT_RELA,     IMAGE_BASE + data_rva + rela_off);
        add_dyn(DT_RELASZ,   rela_sz);
        add_dyn(DT_RELAENT,  sizeof(Elf64_Rela));
        add_dyn(DT_BIND_NOW, 0);
        add_dyn(DT_FLAGS,    DF_BIND_NOW);
        add_dyn(DT_NULL,     0);
        std::size_t dynamic_sz = data.size() - dynamic_off;

        std::size_t data_memsz = std::max(PAGE_ALIGN, align_up(data.size(), PAGE_ALIGN));
        std::size_t src_file_off = has_debug ? align_up(data_file_off + data.size(), PAGE_ALIGN) : 0;
        std::size_t src_file_sz = has_debug ? align_up(src_size, PAGE_ALIGN) : 0;
        std::size_t srcmap_file_off = has_linemap ? (src_file_off + src_file_sz) : 0;
        std::size_t srcmap_file_sz = has_linemap ? align_up(srcmap_size, PAGE_ALIGN) : 0;

        // program headers: PT_INTERP, PT_LOAD(.text), PT_LOAD(.data), PT_DYNAMIC, optional .src/.srcmap
        std::vector<Elf64_Phdr> phdrs;
        std::size_t text_file_off = TEXT_RVA;
        std::size_t interp_len = std::strlen(INTERP_PATH) + 1;

        {
            Elf64_Phdr ph{};
            ph.p_type = PT_INTERP;
            ph.p_flags = PF_R;
            ph.p_offset = INTERP_RVA;
            ph.p_vaddr = IMAGE_BASE + INTERP_RVA;
            ph.p_paddr = ph.p_vaddr;
            ph.p_filesz = interp_len;
            ph.p_memsz = interp_len;
            ph.p_align = 1;
            phdrs.push_back(ph);
        }
        {
            Elf64_Phdr ph{};
            ph.p_type = PT_LOAD;
            ph.p_flags = PF_R | PF_X;
            ph.p_offset = 0;
            ph.p_vaddr = IMAGE_BASE;
            ph.p_paddr = IMAGE_BASE;
            ph.p_filesz = TEXT_RVA + text.size();
            ph.p_memsz = TEXT_RVA + text.size();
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
            ph.p_memsz = data_memsz;
            ph.p_align = PAGE_ALIGN;
            phdrs.push_back(ph);
        }
        {
            Elf64_Phdr ph{};
            ph.p_type = PT_DYNAMIC;
            ph.p_flags = PF_R | PF_W;
            ph.p_offset = data_file_off + dynamic_off;
            ph.p_vaddr = IMAGE_BASE + data_rva + dynamic_off;
            ph.p_paddr = ph.p_vaddr;
            ph.p_filesz = dynamic_sz;
            ph.p_memsz = dynamic_sz;
            ph.p_align = 8;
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
        ehdr.e_ident[4] = 2;  // elfclass64
        ehdr.e_ident[5] = 1;  // elfdata2lsb
        ehdr.e_ident[6] = 1;  // ev_current
        ehdr.e_ident[7] = 0;  // elfosabi_none (sysv)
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
        elf.reserve(has_linemap ? (srcmap_file_off + srcmap_file_sz)
                    : (has_debug ? (src_file_off + src_file_sz) : (data_file_off + data.size())));
        append(elf, ehdr);
        for (const auto& ph : phdrs) {
            append(elf, ph);
        }
        if (elf.size() > INTERP_RVA) {
            throw std::overflow_error("ELF program headers overflowed INTERP_RVA");
        }
        pad_to(elf, INTERP_RVA);
        for (std::size_t i = 0; i < interp_len; ++i) {
            elf.push_back(static_cast<std::uint8_t>(INTERP_PATH[i]));
        }
        pad_to(elf, text_file_off);
        elf.insert(elf.end(), text.begin(), text.end());
        pad_to(elf, data_file_off);
        elf.insert(elf.end(), data.begin(), data.end());

        if (has_debug) {
            pad_to(elf, src_file_off);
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

    // call a local function at target_offset within .text
    static void emit_call_local(std::vector<std::uint8_t>& code, std::size_t target_offset, const char* what) {
        std::size_t pos = code.size();
        std::int32_t rel = checked_rel32(
            static_cast<std::int64_t>(target_offset) - static_cast<std::int64_t>(pos + 5), what);
        emit8(code, 0xE8);
        emit32(code, static_cast<std::uint32_t>(rel));
    }

    // emit inline null-terminated string print via print_impl (rcx = str)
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

    // print unsigned decimal in rax using stack buffer + print_impl
    static void emit_decimal_print(std::vector<std::uint8_t>& code) {
        // preserves rbx, rsi, rdi; clobbers rax, rcx, rdx, r8, r9
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x30); // sub rsp, 0x30
        emit8(code, 0x4C); emit8(code, 0x8D); emit8(code, 0x4C); emit8(code, 0x24); emit8(code, 0x2F); // lea r9, [rsp+0x2f]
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

    // print_impl(const char* rcx) -> sys_write(1, rcx, strlen(rcx))
    // preserves win64 callee-saved regs (rdi, rsi, rbx, rbp, r12-r15)
    static void build_print_impl(std::vector<std::uint8_t>& code) {
        emit8(code, 0x57); // push rdi
        emit8(code, 0x56); // push rsi
        emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC9); // test rcx, rcx
        emit8(code, 0x74); std::size_t jz_done = code.size(); emit8(code, 0);
        // compute strlen(rcx) into rdx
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
        // sys_write(1, rsi, rdx)
        emit8(code, 0xB8); emit32(code, 1); // mov eax, 1 (sys_write)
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
        emit8(code, 0x83); emit8(code, 0xE2); emit8(code, 0x0F); // and edx, 0xf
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
        // sys_write(1, rsp, 16)
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE6); // mov rsi, rsp
        emit8(code, 0xBA); emit32(code, 16); // mov edx, 16
        emit8(code, 0xBF); emit32(code, 1);  // mov edi, 1
        emit8(code, 0xB8); emit32(code, 1);  // mov eax, 1 (sys_write)
        emit8(code, 0x0F); emit8(code, 0x05); // syscall
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC4); emit8(code, 0x20); // add rsp, 0x20
        emit8(code, 0x5E); // pop rsi
        emit8(code, 0x5F); // pop rdi
        emit8(code, 0xC3); // ret
    }

    // emits x86-64 instruction length decoder subroutine:
    // input:  rcx = instruction pointer
    // output: eax = instruction length in bytes (1..15)
    static void emit_insn_len_decoder(std::vector<std::uint8_t>& code) {
        // saves rbx, rsi, rdi; walks legacy prefixes, rex, 0f escape, modrm+sib+disp+imm
        emit8(code, 0x53); // push rbx
        emit8(code, 0x56); // push rsi
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCE); // mov rsi, rcx (start)
        emit8(code, 0x31); emit8(code, 0xDB); // xor ebx, ebx (flags: bit0=66, bit1=rex.w, bit2=has_0f)

        // legacy prefixes: 66, 67, f0, f2, f3, 2e, 36, 3e, 26, 64, 65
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

        // rex prefix: 0x40..0x4f
        emit8(code, 0x89); emit8(code, 0xC2); // mov edx, eax
        emit8(code, 0x83); emit8(code, 0xE2); emit8(code, 0xF0); // and edx, 0xf0
        emit8(code, 0x83); emit8(code, 0xFA); emit8(code, 0x40); // cmp edx, 0x40
        emit8(code, 0x75); std::size_t no_rex = code.size(); emit8(code, 0);
        emit8(code, 0xA8); emit8(code, 0x08); // test al, 8 (rex.w)
        emit8(code, 0x74); std::size_t no_rexw = code.size(); emit8(code, 0);
        emit8(code, 0x83); emit8(code, 0xCB); emit8(code, 0x02); // or ebx, 2
        patch8(code, no_rexw, "no rexw");
        emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6); // inc rsi
        emit8(code, 0x0F); emit8(code, 0xB6); emit8(code, 0x06); // movzx eax, byte [rsi]
        patch8(code, no_rex, "no rex");

        // consume primary opcode byte
        emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6); // inc rsi

        // single-byte no-modrm opcodes we commonly see: 0xcc (int3), 0x90 (nop), 0xc3 (ret)
        emit8(code, 0x3C); emit8(code, 0xCC);
        emit8(code, 0x0F); emit8(code, 0x84); std::size_t je_done_int3 = code.size(); emit32(code, 0);

        // 0x0f two-byte escape
        emit8(code, 0x3C); emit8(code, 0x0F);
        emit8(code, 0x75); std::size_t not_0f = code.size(); emit8(code, 0);
        emit8(code, 0x83); emit8(code, 0xCB); emit8(code, 0x04); // or ebx, 4
        emit8(code, 0x0F); emit8(code, 0xB6); emit8(code, 0x06); // movzx eax, byte [rsi]
        emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6); // inc rsi
        // ud2 = 0f 0b (2 bytes, no modrm!)
        emit8(code, 0x3C); emit8(code, 0x0B);
        emit8(code, 0x0F); emit8(code, 0x84); std::size_t je_done_ud2 = code.size(); emit32(code, 0);
        patch8(code, not_0f, "not 0f");

        // save opcode in r8d
        emit8(code, 0x41); emit8(code, 0x89); emit8(code, 0xC0); // mov r8d, eax

        // parse modrm byte: [rsi], inc rsi
        emit8(code, 0x0F); emit8(code, 0xB6); emit8(code, 0x16); // movzx edx, byte [rsi]
        emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6); // inc rsi
        // mod = edx >> 6, rm = edx & 7, reg = (edx >> 3) & 7
        emit8(code, 0x41); emit8(code, 0x89); emit8(code, 0xD1); // mov r9d, edx (save modrm)
        emit8(code, 0x89); emit8(code, 0xD0); // mov eax, edx
        emit8(code, 0xC1); emit8(code, 0xE8); emit8(code, 0x06); // shr eax, 6 (mod)
        emit8(code, 0x83); emit8(code, 0xE2); emit8(code, 0x07); // and edx, 7 (rm)

        // if mod == 3: no sib, no disp
        emit8(code, 0x83); emit8(code, 0xF8); emit8(code, 0x03);
        emit8(code, 0x74); std::size_t je_mod3 = code.size(); emit8(code, 0);

        // if rm == 4: sib byte present
        emit8(code, 0x83); emit8(code, 0xFA); emit8(code, 0x04);
        emit8(code, 0x75); std::size_t no_sib = code.size(); emit8(code, 0);
        emit8(code, 0x0F); emit8(code, 0xB6); emit8(code, 0x16); // movzx edx, byte [rsi] (sib)
        emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6); // inc rsi
        emit8(code, 0x83); emit8(code, 0xE2); emit8(code, 0x07); // and edx, 7 (sib base)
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



        // re-check common store-imm opcodes cleanly:
        // if !(ebx & 4): c6 -> +1; c7 -> +4 (or +2 if 66); 80/83 -> +1; 81 -> +4; f6 /0 -> +1; f7 /0 -> +4
        emit8(code, 0xF6); emit8(code, 0xC3); emit8(code, 0x04); // test bl, 4
        emit8(code, 0x75); std::size_t done_imm_0f = code.size(); emit8(code, 0);

        // c7 or 81 -> +4 (or +2 if 66 && !rex.w)
        emit8(code, 0x41); emit8(code, 0x81); emit8(code, 0xF8); emit32(code, 0xC7);
        emit8(code, 0x74); std::size_t is_imm32_1 = code.size(); emit8(code, 0);
        emit8(code, 0x41); emit8(code, 0x81); emit8(code, 0xF8); emit32(code, 0x81);
        emit8(code, 0x75); std::size_t not_imm32 = code.size(); emit8(code, 0);
        patch8(code, is_imm32_1, "is imm32");
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC6); emit8(code, 0x04); // add rsi, 4
        emit8(code, 0xEB); std::size_t jmp_done_imm = code.size(); emit8(code, 0);
        patch8(code, not_imm32, "not imm32");

        // c6 or 83 -> +1
        emit8(code, 0x41); emit8(code, 0x81); emit8(code, 0xF8); emit32(code, 0xC6);
        emit8(code, 0x74); std::size_t is_imm8_1 = code.size(); emit8(code, 0);
        emit8(code, 0x41); emit8(code, 0x81); emit8(code, 0xF8); emit32(code, 0x83);
        emit8(code, 0x75); std::size_t not_imm8 = code.size(); emit8(code, 0);
        patch8(code, is_imm8_1, "is imm8");
        emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6); // inc rsi
        patch8(code, not_imm8, "not imm8");
        patch8(code, jmp_done_imm, "done imm");
        patch8(code, done_imm_0f, "done imm 0f");

        // done: eax = rsi - rcx
        patch32(code, je_done_int3);
        patch32(code, je_done_ud2);
        emit8(code, 0x48); emit8(code, 0x29); emit8(code, 0xCE); // sub rsi, rcx
        emit8(code, 0x89); emit8(code, 0xF0); // mov eax, esi
        emit8(code, 0x5E); // pop rsi
        emit8(code, 0x5B); // pop rbx
        emit8(code, 0xC3); // ret
    }

    // linux signal handler (installed via rt_sigaction with sa_siginfo | sa_restorer)
    // sysv abi entry: rdi = sig, rsi = siginfo_t*, rdx = ucontext_t*
    // ucontext_t offsets (x86-64 linux):
    // reg_rax = +0x90, reg_rdx = +0x88, reg_rip = +0xa8, reg_err = +0xc0
    void build_crash_handler(
        std::vector<std::uint8_t>& code,
        std::size_t user_code_offset,
        std::size_t user_code_size,
        std::size_t srcmap_rva,
        std::size_t src_rva,
        std::size_t data_rva,
        ast::HealingMode healing_mode
    ) {
        // first 8 bytes of slot: rt_sigreturn trampoline! (offset crash_handler_offset + 0)
        // wait: entry of handler is at crash_handler_offset, so put trampoline right after handler
        // and return its offset via a helper! actually, even simpler:
        // handler starts at crash_handler_offset. we jump over the 7-byte sigreturn trampoline?
        // no, better: put `jmp handler_body` (2 bytes) at +0, `mov eax, 15; syscall` (7 bytes) at +2!
        // then sa_restorer = crash_handler_offset + 2, sa_handler = crash_handler_offset + 0!
        emit8(code, 0xEB); emit8(code, 0x07); // jmp +7 -> handler_body (at +9)
        // +2: sa_restorer (sys_rt_sigreturn = 15)
        emit8(code, 0xB8); emit32(code, 15);  // mov eax, 15
        emit8(code, 0x0F); emit8(code, 0x05); // syscall

        // +9: handler_body(int sig [rdi], siginfo_t* info [rsi], ucontext_t* uctx [rdx])
        emit8(code, 0x55); // push rbp
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE5); // mov rbp, rsp
        emit8(code, 0x53); // push rbx
        emit8(code, 0x41); emit8(code, 0x54); // push r12 (sig)
        emit8(code, 0x41); emit8(code, 0x55); // push r13 (siginfo_t*)
        emit8(code, 0x41); emit8(code, 0x56); // push r14 (ucontext_t*)
        emit8(code, 0x41); emit8(code, 0x57); // push r15 (crash rip)
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x28); // sub rsp, 0x28

        emit8(code, 0x41); emit8(code, 0x89); emit8(code, 0xFC); // mov r12d, edi (sig)
        emit8(code, 0x49); emit8(code, 0x89); emit8(code, 0xF5); // mov r13, rsi (siginfo)
        emit8(code, 0x49); emit8(code, 0x89); emit8(code, 0xD6); // mov r14, rdx (ucontext)
        emit8(code, 0x4D); emit8(code, 0x8B); emit8(code, 0xBE); emit32(code, 0xA8); // mov r15, [r14 + 0xa8] (reg_rip)

        // banner
        emit_print_inline(code, "\n=== SABLE CRASH DETECTED ===\n\0", 31);

        // identify signal -> print matching sable exception name
        // sigsegv (11) or sigbus (7) -> access_violation
        emit8(code, 0x41); emit8(code, 0x83); emit8(code, 0xFC); emit8(code, 11);
        emit8(code, 0x74); std::size_t is_av1 = code.size(); emit8(code, 0);
        emit8(code, 0x41); emit8(code, 0x83); emit8(code, 0xFC); emit8(code, 7);
        emit8(code, 0x75); std::size_t not_av = code.size(); emit8(code, 0);
        patch8(code, is_av1, "is av");
        emit_print_inline(code, "  Exception: ACCESS_VIOLATION\n\0", 31);
        emit8(code, 0xE9); std::size_t jmp_after_ex1 = code.size(); emit32(code, 0);
        patch8(code, not_av, "not av");

        // sigfpe (8) -> integer_divide_by_zero
        emit8(code, 0x41); emit8(code, 0x83); emit8(code, 0xFC); emit8(code, 8);
        emit8(code, 0x75); std::size_t not_fpe = code.size(); emit8(code, 0);
        emit_print_inline(code, "  Exception: INTEGER_DIVIDE_BY_ZERO\n\0", 37);
        emit8(code, 0xE9); std::size_t jmp_after_ex2 = code.size(); emit32(code, 0);
        patch8(code, not_fpe, "not fpe");

        // sigill (4) -> illegal_instruction
        emit8(code, 0x41); emit8(code, 0x83); emit8(code, 0xFC); emit8(code, 4);
        emit8(code, 0x75); std::size_t not_ill = code.size(); emit8(code, 0);
        emit_print_inline(code, "  Exception: ILLEGAL_INSTRUCTION\n\0", 34);
        emit8(code, 0xE9); std::size_t jmp_after_ex3 = code.size(); emit32(code, 0);
        patch8(code, not_ill, "not ill");

        // sigtrap (5) -> breakpoint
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

        // print rip
        emit_print_inline(code, "  RIP: 0x\0", 10);
        emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xF9); // mov rcx, r15
        emit_call_local(code, PRINT_HEX_OFFSET, "crash rip hex");
        emit_print_inline(code, "\n\0", 2);

        // source line map lookup if srcmap_rva != 0
        if (srcmap_rva != 0) {
            // user_off = r15 - (image_base + text_rva + user_code_offset)
            std::uint64_t user_base = IMAGE_BASE + TEXT_RVA + user_code_offset;
            emit8(code, 0x48); emit8(code, 0xB8); emit64(code, user_base); // mov rax, user_base
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xF9); // mov rcx, r15
            emit8(code, 0x48); emit8(code, 0x29); emit8(code, 0xC1); // sub rcx, rax (user_off)
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xF9); emit32(code, static_cast<std::uint32_t>(user_code_size));
            emit8(code, 0x0F); emit8(code, 0x83); std::size_t jae_no_line = code.size(); emit32(code, 0);

            // walk srcmap: [uint32 count] followed by count * {uint32 code_offset, uint32 line}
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
            // auto-heal: decode faulting instruction length, zero rax/rdx on div0 or av load, advance reg_rip
            // if sigfpe (8): zero reg_rax (+0x90) and reg_rdx (+0x88)
            emit8(code, 0x41); emit8(code, 0x83); emit8(code, 0xFC); emit8(code, 8);
            emit8(code, 0x75); std::size_t not_heal_fpe = code.size(); emit8(code, 0);
            emit8(code, 0x49); emit8(code, 0xC7); emit8(code, 0x86); emit32(code, 0x90); emit32(code, 0); // mov qword [r14+0x90], 0
            emit8(code, 0x49); emit8(code, 0xC7); emit8(code, 0x86); emit32(code, 0x88); emit32(code, 0); // mov qword [r14+0x88], 0
            patch8(code, not_heal_fpe, "not heal fpe");

            // if sigsegv/sigbus and read fault (!(reg_err & 2)): zero reg_rax (+0x90) so loaded value is safely 0
            emit8(code, 0x41); emit8(code, 0x83); emit8(code, 0xFC); emit8(code, 11);
            emit8(code, 0x75); std::size_t not_heal_av = code.size(); emit8(code, 0);
            emit8(code, 0x41); emit8(code, 0xF6); emit8(code, 0x86); emit32(code, 0xC0); emit8(code, 0x02); // test byte [r14+0xc0], 2
            emit8(code, 0x75); std::size_t av_is_write = code.size(); emit8(code, 0);
            emit8(code, 0x49); emit8(code, 0xC7); emit8(code, 0x86); emit32(code, 0x90); emit32(code, 0); // mov qword [r14+0x90], 0
            patch8(code, av_is_write, "av write");
            patch8(code, not_heal_av, "not heal av");

            // call insn_len_decoder(rcx = r15)
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xF9); // mov rcx, r15
            emit8(code, 0xE8); std::size_t call_dec_fixup = code.size(); emit32(code, 0);
            // advance [r14 + 0xa8] (reg_rip) by eax
            emit8(code, 0x48); emit8(code, 0x98); // cdqe
            emit8(code, 0x49); emit8(code, 0x01); emit8(code, 0x86); emit32(code, 0xA8); // add [r14+0xa8], rax

            emit_print_inline(code, "  [HEAL] skipped faulting instruction, continuing\n\0", 51);

            // epilogue: return to kernel via sa_restorer (rt_sigreturn)
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC4); emit8(code, 0x28);
            emit8(code, 0x41); emit8(code, 0x5F);
            emit8(code, 0x41); emit8(code, 0x5E);
            emit8(code, 0x41); emit8(code, 0x5D);
            emit8(code, 0x41); emit8(code, 0x5C);
            emit8(code, 0x5B);
            emit8(code, 0x5D);
            emit8(code, 0xC3);

            // emit instruction length decoder subroutine right here
            patch32(code, call_dec_fixup);
            emit_insn_len_decoder(code);
        } else {
            // non-auto healing (freeze / off): exit with 128 + sig
            emit8(code, 0x44); emit8(code, 0x89); emit8(code, 0xE7); // mov edi, r12d
            emit8(code, 0x81); emit8(code, 0xC7); emit32(code, 128); // add edi, 128
            emit8(code, 0xB8); emit32(code, 231); // sys_exit_group
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0xEB); emit8(code, 0xFE);
        }
        (void)src_rva;
        (void)data_rva;
    }

    // emit linux signal handler installer helper (called from _start when healing != off,
    // and also used as the addvectoredexceptionhandler shim!).
    // installs crash_handler_va with sa_siginfo|sa_restorer for sigsegv(11), sigbus(7), sigfpe(8), sigill(4), sigtrap(5).
    static void emit_install_signal_handlers(std::vector<std::uint8_t>& code) {
        // struct kernel_sigaction { void* sa_handler; uint64_t sa_flags; void* sa_restorer; uint64_t sa_mask; } (32 bytes)
        emit8(code, 0x57); // push rdi
        emit8(code, 0x56); // push rsi
        emit8(code, 0x53); // push rbx
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x28); // sub rsp, 0x28

        std::uint64_t handler_va = IMAGE_BASE + TEXT_RVA + CRASH_HANDLER_OFFSET;
        std::uint64_t restorer_va = handler_va + 2;
        constexpr std::uint64_t SA_FLAGS = 0x04000004ULL; // sa_restorer (0x04000000) | sa_siginfo (0x04)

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
            emit8(code, 0x31); emit8(code, 0xD2); // rdx = null
            emit8(code, 0x41); emit8(code, 0xBA); emit32(code, 8); // r10d = 8 (sizeof sigset_t)
            emit8(code, 0xB8); emit32(code, 13); // eax = 13 (sys_rt_sigaction)
            emit8(code, 0x0F); emit8(code, 0x05); // syscall
        }

        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC4); emit8(code, 0x28);
        emit8(code, 0x5B); // pop rbx
        emit8(code, 0x5E); // pop rsi
        emit8(code, 0x5F); // pop rdi
        emit8(code, 0xB8); emit32(code, 1); // return non-null handle
        emit8(code, 0xC3);
    }

    // build all 32 linux syscall runtime shims (win64 abi -> linux x86-64 syscalls)
    std::uint64_t build_runtime_shims(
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

        // 2. stub_ret1: mov eax, 1; ret (getprocessheap, allocconsole, setconsoletitlea, setconsolemode)
        std::uint64_t stub_ret1 = addr_here();
        emit8(code, 0xB8); emit32(code, 1); emit8(code, 0xC3);

        // 3. exitprocess(rcx = code) -> sys_exit_group(231, rdi = rcx & 0xff)
        std::uint64_t fn_exit = addr_here();
        emit8(code, 0x0F); emit8(code, 0xB6); emit8(code, 0xF9); // movzx edi, cl
        emit8(code, 0xB8); emit32(code, 231); // sys_exit_group
        emit8(code, 0x0F); emit8(code, 0x05);
        emit8(code, 0xEB); emit8(code, 0xFE);

        // 4. getcurrentprocessid() -> sys_getpid(39)
        std::uint64_t fn_getpid = addr_here();
        emit8(code, 0xB8); emit32(code, 39);
        emit8(code, 0x0F); emit8(code, 0x05);
        emit8(code, 0xC3);

        // 5. getstdhandle(rcx) -> -11->1, -12->2, -10->0
        std::uint64_t fn_getstd = addr_here();
        emit8(code, 0xB8); emit32(code, 1);
        emit8(code, 0x83); emit8(code, 0xF9); emit8(code, static_cast<std::uint8_t>(-10));
        emit8(code, 0x75); emit8(code, 0x03);
        emit8(code, 0x31); emit8(code, 0xC0); emit8(code, 0xC3);
        emit8(code, 0x83); emit8(code, 0xF9); emit8(code, static_cast<std::uint8_t>(-12));
        emit8(code, 0x75); emit8(code, 0x06);
        emit8(code, 0xB8); emit32(code, 2); emit8(code, 0xC3);
        emit8(code, 0xC3);

        // 6. sleep(rcx = ms) -> sys_nanosleep(35, &ts, null)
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
        emit8(code, 0xB8); emit32(code, 35); // sys_nanosleep
        emit8(code, 0x0F); emit8(code, 0x05);
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC4); emit8(code, 0x18);
        emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);

        // 7. gettickcount64() -> sys_clock_gettime(228, clock_monotonic=1, &ts) -> sec*1000 + nsec/1000000
        std::uint64_t fn_tick = addr_here();
        emit8(code, 0x57); emit8(code, 0x56);
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x18);
        emit8(code, 0xBF); emit32(code, 1); // clock_monotonic
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE6); // rsi = rsp
        emit8(code, 0xB8); emit32(code, 228); // sys_clock_gettime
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

        // 8. heapalloc(rcx=heap, rdx=flags, r8=size) -> o(1) power-of-two segregated free-list + 8mb arena + thp mmap
        // layout at heap_state_va (in .data, 4kb zeroed):
        // +0x00: uint32 spinlock
        // +0x08: uint64 arena_cur
        // +0x10: uint64 arena_end
        // +0x20..+0x9f: uint64 freelist[16] (payload sizes 32, 64, 128, ..., 1mb)
        // header at [user_ptr - 32]:
        // [user_ptr - 32]: uint64 total_bytes (payload + 32, or mmap_size)
        // [user_ptr - 24]: uint64 tag (1 = direct mmap, 0x100 + bucket = pooled)
        std::uint64_t fn_heap_alloc = addr_here();
        {
            std::uint64_t heap_state_va = IMAGE_BASE + data_rva + HEAP_STATE_OFFSET;
            // save win64 callee-saved regs: rbx, rdi, rsi, r12, r13
            emit8(code, 0x53); // push rbx
            emit8(code, 0x57); // push rdi
            emit8(code, 0x56); // push rsi
            emit8(code, 0x41); emit8(code, 0x54); // push r12 (flags)
            emit8(code, 0x41); emit8(code, 0x55); // push r13 (bucket)
            emit8(code, 0x49); emit8(code, 0x89); emit8(code, 0xD4); // mov r12, rdx (save flags)

            // reject negative or overflow-prone sizes (>= 2^63) immediately
            emit8(code, 0x4D); emit8(code, 0x85); emit8(code, 0xC0); // test r8, r8
            emit8(code, 0x79); std::size_t size_non_neg = code.size(); emit8(code, 0); // jns
            emit8(code, 0x31); emit8(code, 0xC0); // xor eax, eax
            emit8(code, 0x41); emit8(code, 0x5D); // pop r13
            emit8(code, 0x41); emit8(code, 0x5C); // pop r12
            emit8(code, 0x5E); // pop rsi
            emit8(code, 0x5F); // pop rdi
            emit8(code, 0x5B); // pop rbx
            emit8(code, 0xC3); // ret
            patch8(code, size_non_neg, "alloc size non-neg");

            // if size > 1mb (0x100000): direct sys_mmap (+ madv_hugepage if >= 2mb)
            emit8(code, 0x49); emit8(code, 0x81); emit8(code, 0xF8); emit32(code, 1024 * 1024);
            emit8(code, 0x0F); emit8(code, 0x86); std::size_t jbe_pooled = code.size(); emit32(code, 0);

            // large allocation path: rbx = align_up(r8 + 32, 4096)
            emit8(code, 0x49); emit8(code, 0x8D); emit8(code, 0x98); emit32(code, 32 + 4095); // lea rbx, [r8+4127]
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xE3); emit32(code, 0xFFFFF000); // and rbx, ~4095
            emit8(code, 0x31); emit8(code, 0xFF); // rdi = 0
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xDE); // rsi = rbx
            emit8(code, 0xBA); emit32(code, 3); // prot_read|prot_write
            emit8(code, 0x41); emit8(code, 0xBA); emit32(code, 0x22); // map_private|map_anonymous
            emit8(code, 0x49); emit8(code, 0xC7); emit8(code, 0xC0); emit32(code, static_cast<std::uint32_t>(-1));
            emit8(code, 0x45); emit8(code, 0x31); emit8(code, 0xC9);
            emit8(code, 0xB8); emit32(code, 9); // sys_mmap
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x48); emit8(code, 0x3D); emit32(code, 0xFFFFF000);
            emit8(code, 0x72); std::size_t mmap_ok = code.size(); emit8(code, 0);
            emit8(code, 0x31); emit8(code, 0xC0);
            emit8(code, 0xE9); std::size_t jmp_ret_fail = code.size(); emit32(code, 0);
            patch8(code, mmap_ok, "mmap ok");

            // if rbx >= 2mb: hint madv_hugepage (14) via sys_madvise (28) to slash page faults on huge simd arrays
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xFB); emit32(code, 2 * 1024 * 1024);
            emit8(code, 0x72); std::size_t skip_thp = code.size(); emit8(code, 0);
            emit8(code, 0x50); // save rax
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xC7); // rdi = ptr
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xDE); // rsi = len
            emit8(code, 0xBA); emit32(code, 14); // madv_hugepage
            emit8(code, 0xB8); emit32(code, 28); // sys_madvise
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x58); // restore rax
            patch8(code, skip_thp, "skip thp");

            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x18); // [rax] = mapped_size
            emit8(code, 0x48); emit8(code, 0xC7); emit8(code, 0x40); emit8(code, 0x08); emit32(code, 1); // [rax+8] = 1 (mmap)
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC0); emit8(code, 0x20); // return ptr + 32
            emit8(code, 0xE9); std::size_t jmp_ret_large = code.size(); emit32(code, 0);

            // pooled path: size <= 1mb
            patch32(code, jbe_pooled);
            // r8 = max(r8, 32)
            emit8(code, 0x49); emit8(code, 0x83); emit8(code, 0xF8); emit8(code, 32);
            emit8(code, 0x73); emit8(code, 0x06); // jae +6
            emit8(code, 0x41); emit8(code, 0xB8); emit32(code, 32); // mov r8d, 32 (6 bytes)

            // bucket r13 = bsr(r8 - 1) - 4  (32->0, 33..64->1, ..., 1m->15)
            emit8(code, 0x49); emit8(code, 0x8D); emit8(code, 0x48); emit8(code, 0xFF); // lea rcx, [r8-1]
            emit8(code, 0x4C); emit8(code, 0x0F); emit8(code, 0xBD); emit8(code, 0xE9); // bsr r13, rcx
            emit8(code, 0x49); emit8(code, 0x83); emit8(code, 0xED); emit8(code, 0x04); // sub r13, 4

            // rbx = (32 << r13) + 32  (payload_size = 32 << r13, total = payload + 32)
            emit8(code, 0x44); emit8(code, 0x89); emit8(code, 0xE9); // mov ecx, r13d
            emit8(code, 0xBB); emit32(code, 32); // mov ebx, 32
            emit8(code, 0x48); emit8(code, 0xD3); emit8(code, 0xE3); // shl rbx, cl (payload_size)

            // acquire spinlock at heap_state_va (rdi) only if multi_threaded ([rdi+0x18] != 0)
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

            // check freelist[r13] at [rdi + 0x20 + r13*8]
            emit8(code, 0x4A); emit8(code, 0x8B); emit8(code, 0x44); emit8(code, 0xEF); emit8(code, 0x20); // mov rax, [rdi + r13*8 + 0x20]
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC0); // test rax, rax
            emit8(code, 0x74); std::size_t fl_empty = code.size(); emit8(code, 0);

            // pop from freelist[r13]
            emit8(code, 0x48); emit8(code, 0x8B); emit8(code, 0x10); // mov rdx, [rax] (next)
            emit8(code, 0x4A); emit8(code, 0x89); emit8(code, 0x54); emit8(code, 0xEF); emit8(code, 0x20); // mov [rdi + r13*8 + 0x20], rdx
            emit8(code, 0xC7); emit8(code, 0x07); emit32(code, 0); // unlock!
            // if heap_zero_memory (r12 & 8): zero rbx bytes at rax using rep stosq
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

            // freelist empty -> bump allocate (rbx + 32) from 8mb arena
            patch8(code, fl_empty, "fl empty");
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC3); emit8(code, 0x20); // add rbx, 32 (total)
            emit8(code, 0x48); emit8(code, 0x8B); emit8(code, 0x47); emit8(code, 0x08); // rax = cur
            emit8(code, 0x48); emit8(code, 0x8D); emit8(code, 0x0C); emit8(code, 0x18); // rcx = cur + total
            emit8(code, 0x48); emit8(code, 0x3B); emit8(code, 0x4F); emit8(code, 0x10); // cmp rcx, end
            emit8(code, 0x76); std::size_t fits = code.size(); emit8(code, 0);

            // refill 8mb arena via sys_mmap (already zeroed by kernel!)
            emit8(code, 0x57); // save rdi
            emit8(code, 0x31); emit8(code, 0xFF);
            emit8(code, 0xBE); emit32(code, 8 * 1024 * 1024); // 8mb
            emit8(code, 0xBA); emit32(code, 3);
            emit8(code, 0x41); emit8(code, 0xBA); emit32(code, 0x22);
            emit8(code, 0x49); emit8(code, 0xC7); emit8(code, 0xC0); emit32(code, static_cast<std::uint32_t>(-1));
            emit8(code, 0x45); emit8(code, 0x31); emit8(code, 0xC9);
            emit8(code, 0xB8); emit32(code, 9); // sys_mmap
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x5F); // restore rdi
            emit8(code, 0x48); emit8(code, 0x8D); emit8(code, 0x90); emit32(code, 8 * 1024 * 1024);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x57); emit8(code, 0x10); // end = rax + 8mb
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

        // 9. heapfree(rcx=heap, rdx=flags, r8=ptr) -> o(1) push onto segregated free-list or sys_munmap
        std::uint64_t fn_heap_free = addr_here();
        {
            std::uint64_t heap_state_va = IMAGE_BASE + data_rva + HEAP_STATE_OFFSET;
            emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x4D); emit8(code, 0x85); emit8(code, 0xC0); // test r8, r8
            emit8(code, 0x74); std::size_t jz_null = code.size(); emit8(code, 0);
            emit8(code, 0x49); emit8(code, 0x8B); emit8(code, 0x40); emit8(code, 0xE8); // mov rax, [r8-24] (tag)
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xF8); emit8(code, 0x01); // cmp rax, 1 (mmap?)
            emit8(code, 0x75); std::size_t not_mmap = code.size(); emit8(code, 0);
            // direct munmap path
            emit8(code, 0x49); emit8(code, 0x8D); emit8(code, 0x78); emit8(code, 0xE0); // lea rdi, [r8-32]
            emit8(code, 0x48); emit8(code, 0x8B); emit8(code, 0x37); // mov rsi, [rdi]
            emit8(code, 0xB8); emit32(code, 11); // sys_munmap
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0xEB); std::size_t jmp_done_mmap = code.size(); emit8(code, 0);

            // pooled path: tag >= 0x100 -> bucket = tag - 0x100
            patch8(code, not_mmap, "free not mmap");
            emit8(code, 0x48); emit8(code, 0x2D); emit32(code, 0x100); // sub rax, 0x100
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xF8); emit8(code, 16); // cmp rax, 16
            emit8(code, 0x73); std::size_t bad_tag = code.size(); emit8(code, 0); // jae done
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xC6); // mov rsi, rax (bucket)
            emit8(code, 0x48); emit8(code, 0xBF); emit64(code, heap_state_va);
            // acquire spinlock only if multi_threaded ([rdi+0x18] != 0)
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
            // push r8 onto freelist[rsi]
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

        // 9b. heaprealloc(rcx=heap, rdx=flags, r8=ptr, r9=new_size) -> in-place / sys_mremap / alloc+copy+free
        std::uint64_t fn_heap_realloc = addr_here();
        {
            // if ptr == 0: tail-call heapalloc(rcx, rdx, r9)
            emit8(code, 0x4D); emit8(code, 0x85); emit8(code, 0xC0); // test r8, r8
            emit8(code, 0x75); std::size_t non_null = code.size(); emit8(code, 0);
            emit8(code, 0x4D); emit8(code, 0x89); emit8(code, 0xC8); // mov r8, r9
            emit8(code, 0xE9); emit32(code, checked_rel32(
                static_cast<std::int64_t>(fn_heap_alloc) - static_cast<std::int64_t>(addr_here() + 4), "realloc->alloc"));
            patch8(code, non_null, "realloc non-null");

            // save win64 callee-saved regs: rbx, rdi, rsi, r12, r13, r14
            emit8(code, 0x53); // push rbx
            emit8(code, 0x57); // push rdi
            emit8(code, 0x56); // push rsi
            emit8(code, 0x41); emit8(code, 0x54); // push r12 (old_ptr)
            emit8(code, 0x41); emit8(code, 0x55); // push r13 (new_size)
            emit8(code, 0x41); emit8(code, 0x56); // push r14 (flags)
            emit8(code, 0x4D); emit8(code, 0x89); emit8(code, 0xC4); // mov r12, r8
            emit8(code, 0x4D); emit8(code, 0x89); emit8(code, 0xCD); // mov r13, r9
            emit8(code, 0x49); emit8(code, 0x89); emit8(code, 0xD6); // mov r14, rdx

            // reject negative or overflow-prone new_size (>= 2^63) immediately
            emit8(code, 0x4D); emit8(code, 0x85); emit8(code, 0xED); // test r13, r13
            emit8(code, 0x79); std::size_t rsize_non_neg = code.size(); emit8(code, 0); // jns
            emit8(code, 0x31); emit8(code, 0xC0); // xor eax, eax
            emit8(code, 0x41); emit8(code, 0x5E); // pop r14
            emit8(code, 0x41); emit8(code, 0x5D); // pop r13
            emit8(code, 0x41); emit8(code, 0x5C); // pop r12
            emit8(code, 0x5E); // pop rsi
            emit8(code, 0x5F); // pop rdi
            emit8(code, 0x5B); // pop rbx
            emit8(code, 0xC3); // ret
            patch8(code, rsize_non_neg, "realloc size non-neg");

            // read header: rbx = old_total ([r12-32]), rax = tag ([r12-24])
            emit8(code, 0x49); emit8(code, 0x8B); emit8(code, 0x5C); emit8(code, 0x24); emit8(code, 0xE0); // mov rbx, [r12-32]
            emit8(code, 0x49); emit8(code, 0x8B); emit8(code, 0x44); emit8(code, 0x24); emit8(code, 0xE8); // mov rax, [r12-24]

            // fast path: if new_size + 32 <= old_total, return old_ptr in-place!
            emit8(code, 0x49); emit8(code, 0x8D); emit8(code, 0x4D); emit8(code, 0x20); // lea rcx, [r13+32]
            emit8(code, 0x48); emit8(code, 0x39); emit8(code, 0xD9); // cmp rcx, rbx
            emit8(code, 0x77); std::size_t need_grow = code.size(); emit8(code, 0);
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xE0); // mov rax, r12
            emit8(code, 0xE9); std::size_t jmp_ret_inplace = code.size(); emit32(code, 0);

            patch8(code, need_grow, "realloc grow");
            // if tag == 1 (direct mmap): zero-copy sys_mremap(25, r12-32, old_total, align_up(new_size+32, 4096), mremap_maymove=1)
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xF8); emit8(code, 0x01); // cmp rax, 1
            emit8(code, 0x75); std::size_t not_mmap_ra = code.size(); emit8(code, 0);
            emit8(code, 0x49); emit8(code, 0x8D); emit8(code, 0x55); emit8(code, 0x20); // lea rdx, [r13+32]
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xC2); emit32(code, 4095);
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xE2); emit32(code, 0xFFFFF000); // rdx = new_total
            emit8(code, 0x49); emit8(code, 0x8D); emit8(code, 0x7C); emit8(code, 0x24); emit8(code, 0xE0); // lea rdi, [r12-32]
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xDE); // mov rsi, rbx (old_total)
            emit8(code, 0x41); emit8(code, 0xBA); emit32(code, 1); // r10 = mremap_maymove
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xD3); // save new_total in rbx
            emit8(code, 0xB8); emit32(code, 25); // sys_mremap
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

            // pooled grow path: alloc new_size, copy (old_total - 32) bytes, free old_ptr
            patch8(code, not_mmap_ra, "realloc pooled");
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x28); // shadow + align
            emit8(code, 0x31); emit8(code, 0xC9); // rcx = 0
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xF2); // rdx = flags
            emit8(code, 0x4D); emit8(code, 0x89); emit8(code, 0xE8); // r8 = new_size
            emit_call_local(code, static_cast<std::size_t>(fn_heap_alloc - (IMAGE_BASE + TEXT_RVA)), "realloc alloc");
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC0);
            emit8(code, 0x74); std::size_t alloc_fail = code.size(); emit8(code, 0);
            // copy (old_total - 32) bytes: rax = new_ptr
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xC7); // rdi = new_ptr
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xE6); // rsi = old_ptr
            emit8(code, 0x48); emit8(code, 0x8D); emit8(code, 0x4B); emit8(code, 0xE0); // rcx = old_total - 32
            emit8(code, 0x50); // save new_ptr
            emit8(code, 0xF3); emit8(code, 0xA4); // rep movsb
            // free old_ptr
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

        // 10. virtualalloc(rcx=addr, rdx=size, r8=type, r9=protect) -> sys_mmap
        std::uint64_t fn_valloc = addr_here();
        {
            emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF); // rdi = addr
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xD6); // rsi = size
            emit8(code, 0xBA); emit32(code, 7); // prot_read|prot_write|prot_exec (supports jit & rw)
            emit8(code, 0x41); emit8(code, 0xBA); emit32(code, 0x22); // map_private|map_anonymous
            emit8(code, 0x49); emit8(code, 0xC7); emit8(code, 0xC0); emit32(code, static_cast<std::uint32_t>(-1));
            emit8(code, 0x45); emit8(code, 0x31); emit8(code, 0xC9);
            emit8(code, 0xB8); emit32(code, 9); // sys_mmap
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x48); emit8(code, 0x3D); emit32(code, 0xFFFFF000);
            emit8(code, 0x72); emit8(code, 0x02);
            emit8(code, 0x31); emit8(code, 0xC0);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);
        }

        // 11. virtualfree(rcx=addr, rdx=size, r8=type) -> sys_munmap
        std::uint64_t fn_vfree = addr_here();
        {
            emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xD2);
            emit8(code, 0x75); emit8(code, 0x05);
            emit8(code, 0xBA); emit32(code, 4096);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF); // rdi = addr
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xD6); // rsi = size
            emit8(code, 0xB8); emit32(code, 11); // sys_munmap
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0xB8); emit32(code, 1);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);
        }

        // 12. virtualprotect(rcx=addr, rdx=size, r8=new_prot, r9=old_prot_ptr) -> sys_mprotect
        std::uint64_t fn_vprot = addr_here();
        {
            emit8(code, 0x57); emit8(code, 0x56);
            // write dummy old_prot (0x40 = page_execute_readwrite) if r9 != 0
            emit8(code, 0x4D); emit8(code, 0x85); emit8(code, 0xC9);
            emit8(code, 0x74); emit8(code, 0x07);
            emit8(code, 0x41); emit8(code, 0xC7); emit8(code, 0x01); emit32(code, 0x40);
            // page-align addr down and add offset to size
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF); // rdi = addr
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xE7); emit32(code, 0xFFFFF000); // rdi &= ~0xfff
            emit8(code, 0x48); emit8(code, 0x29); emit8(code, 0xF9); // rcx = addr - rdi
            emit8(code, 0x48); emit8(code, 0x8D); emit8(code, 0x34); emit8(code, 0x0A); // rsi = size + offset
            emit8(code, 0xBA); emit32(code, 7); // prot_read|prot_write|prot_exec
            emit8(code, 0xB8); emit32(code, 10); // sys_mprotect
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0xB8); emit32(code, 1);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);
        }

        // 13. createfilea(rcx=path, rdx=access, r8=share, r9=sec, [rsp+0x28]=disp) -> sys_openat(257, -100, path, flags, 0644)
        std::uint64_t fn_create_file = addr_here();
        {
            // note: on entry, [rsp+0x28] is disp (5th arg). after push rdi; push rsi (+16), it's [rsp+0x38].
            emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCE); // rsi = path (rcx)
            emit8(code, 0x48); emit8(code, 0x8B); emit8(code, 0x44); emit8(code, 0x24); emit8(code, 0x38); // rax = disp
            // disp == 3 (open_existing) -> o_rdonly (0); else o_wronly|o_creat|o_trunc (0x241)
            emit8(code, 0x31); emit8(code, 0xD2); // edx = 0 (o_rdonly)
            emit8(code, 0x83); emit8(code, 0xF8); emit8(code, 0x03);
            emit8(code, 0x74); emit8(code, 0x05);
            emit8(code, 0xBA); emit32(code, 0x241); // o_wronly|o_creat|o_trunc
            emit8(code, 0x48); emit8(code, 0xC7); emit8(code, 0xC7); emit32(code, static_cast<std::uint32_t>(-100)); // at_fdcwd
            emit8(code, 0x41); emit8(code, 0xBA); emit32(code, 0644); // mode = 0644
            emit8(code, 0xB8); emit32(code, 257); // sys_openat
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC0); // test rax, rax
            emit8(code, 0x79); emit8(code, 0x07); // jns ok
            emit8(code, 0x48); emit8(code, 0xC7); emit8(code, 0xC0); emit32(code, static_cast<std::uint32_t>(-1)); // invalid_handle_value
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);
        }

        // 14. getfilesize(rcx=fd, rdx=high_ptr) -> sys_fstat(5, fd, &st) -> st.st_size ([rsp+48])
        std::uint64_t fn_get_file_size = addr_here();
        {
            emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xEC); emit32(code, 0xA0); // 160 bytes for struct stat
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF); // rdi = fd
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE6); // rsi = rsp
            emit8(code, 0xB8); emit32(code, 5); // sys_fstat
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

        // 15. readfile(rcx=fd, rdx=buf, r8=len, r9=bytes_read_ptr) -> sys_read(0)
        std::uint64_t fn_read_file = addr_here();
        {
            emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF); // rdi = fd
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xD6); // rsi = buf
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xC2); // rdx = len
            emit8(code, 0x31); emit8(code, 0xC0); // sys_read = 0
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

        // 16. writefile / writeconsolea(rcx=fd, rdx=buf, r8=len, r9=bytes_written_ptr) -> sys_write(1)
        std::uint64_t fn_write_file = addr_here();
        {
            emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF); // rdi = fd
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xD6); // rsi = buf
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xC2); // rdx = len
            emit8(code, 0xB8); emit32(code, 1); // sys_write = 1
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

        // 17. closehandle(rcx=handle) -> if 0 <= rcx < 0x10000: sys_close(3); else no-op
        std::uint64_t fn_close_handle = addr_here();
        {
            emit8(code, 0x57);
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xF9); emit32(code, 0x10000);
            emit8(code, 0x73); std::size_t skip = code.size(); emit8(code, 0);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF); // rdi = fd
            emit8(code, 0xB8); emit32(code, 3); // sys_close
            emit8(code, 0x0F); emit8(code, 0x05);
            patch8(code, skip, "close non-fd");
            emit8(code, 0xB8); emit32(code, 1);
            emit8(code, 0x5F); emit8(code, 0xC3);
        }

        // 18. getsysteminfo(rcx=sysinfo_ptr) -> sys_sched_getaffinity(204, 0, 128, mask) -> popcnt -> [rcx+32]
        std::uint64_t fn_get_sysinfo = addr_here();
        {
            emit8(code, 0x53); emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCB); // rbx = sysinfo_ptr
            emit8(code, 0x48); emit8(code, 0x81); emit8(code, 0xEC); emit32(code, 0x80); // 128-byte mask
            emit8(code, 0x31); emit8(code, 0xFF); // rdi = 0 (self)
            emit8(code, 0xBE); emit32(code, 128); // rsi = 128
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE2); // rdx = rsp
            emit8(code, 0xB8); emit32(code, 204); // sys_sched_getaffinity
            emit8(code, 0x0F); emit8(code, 0x05);
            // count set bits across returned bytes (or default 4 on error)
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

        // 19. createeventa(rcx=sec, rdx=manual_reset, r8=init_state, r9=name) -> 16-byte event {state, manual_reset}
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

        // 20. setevent(rcx=evt_ptr) -> state = 1; sys_futex(202, rcx, futex_wake=1, 0x7fffffff)
        std::uint64_t fn_set_event = addr_here();
        {
            emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC9);
            emit8(code, 0x74); std::size_t jz_null = code.size(); emit8(code, 0);
            emit8(code, 0xB8); emit32(code, 1);
            emit8(code, 0x87); emit8(code, 0x01); // xchg [rcx], eax (full barrier)
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF); // rdi = evt_ptr
            emit8(code, 0xBE); emit32(code, 1); // futex_wake
            emit8(code, 0xBA); emit32(code, 0x7FFFFFFF);
            emit8(code, 0xB8); emit32(code, 202); // sys_futex
            emit8(code, 0x0F); emit8(code, 0x05);
            patch8(code, jz_null, "set_event null");
            emit8(code, 0xB8); emit32(code, 1);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);
        }

        // 21. waitforsingleobject(rcx=handle, rdx=timeout_ms) -> futex wait on [rcx] != 0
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
            // if manual_reset == 0 ([rbx+4] == 0), atomically reset 1 -> 0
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
            emit8(code, 0x31); emit8(code, 0xF6); // rsi = futex_wait (0)
            emit8(code, 0x31); emit8(code, 0xD2); // rdx = 0 (expected val)
            emit8(code, 0x45); emit8(code, 0x31); emit8(code, 0xD2); // r10 = null (infinite)
            emit8(code, 0xB8); emit32(code, 202); // sys_futex
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0xEB);
            emit8(code, static_cast<std::uint8_t>(checked_rel8(
                static_cast<std::int64_t>(wait_loop) - static_cast<std::int64_t>(code.size() + 1), "wait loop")));

            patch8(code, jz_null, "wait null");
            patch8(code, done_manual, "wait manual");
            patch8(code, done_auto, "wait auto");
            emit8(code, 0x31); emit8(code, 0xC0); // wait_object_0 = 0
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0x5B); emit8(code, 0xC3);
        }

        // 22. waitformultipleobjects(rcx=count, rdx=handles_arr, r8=wait_all, r9=timeout)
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

        // 23. createthread(rcx=sec, rdx=stack, r8=start_fn, r9=param) -> sys_clone(56)
        std::uint64_t fn_create_thread = addr_here();
        {
            emit8(code, 0x53); emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xC3); // rbx = start_fn (r8)
            emit8(code, 0x4C); emit8(code, 0x89); emit8(code, 0xCE); // rsi = param (r9)
            // mmap 1mb stack
            emit8(code, 0x56); // save param
            emit8(code, 0x31); emit8(code, 0xFF); // rdi = 0
            emit8(code, 0xBE); emit32(code, 1024 * 1024); // rsi = 1mb
            emit8(code, 0xBA); emit32(code, 3); // prot_read|prot_write
            emit8(code, 0x41); emit8(code, 0xBA); emit32(code, 0x22); // map_private|map_anonymous
            emit8(code, 0x49); emit8(code, 0xC7); emit8(code, 0xC0); emit32(code, static_cast<std::uint32_t>(-1));
            emit8(code, 0x45); emit8(code, 0x31); emit8(code, 0xC9);
            emit8(code, 0xB8); emit32(code, 9); // sys_mmap
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x5E); // restore rsi = param
            // tcb = stack_base + 1mb - 64 (16-byte aligned)
            emit8(code, 0x48); emit8(code, 0x05); emit32(code, 1024 * 1024 - 64); // rax = tcb
            emit8(code, 0xC7); emit8(code, 0x00); emit32(code, 0); // [tcb+0] = done_futex = 0
            emit8(code, 0xC7); emit8(code, 0x40); emit8(code, 0x04); emit32(code, 1); // [tcb+4] = manual_reset = 1
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x58); emit8(code, 0x08); // [tcb+8] = start_fn
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x70); emit8(code, 0x10); // [tcb+16] = param
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xC3); // rbx = tcb

            // mark heap allocator multi-threaded before spawning worker
            {
                std::uint64_t mt_flag_va = IMAGE_BASE + data_rva + HEAP_STATE_OFFSET + 0x18;
                emit8(code, 0x48); emit8(code, 0xB8); emit64(code, mt_flag_va); // mov rax, mt_flag_va
                emit8(code, 0xC7); emit8(code, 0x00); emit32(code, 1); // mov dword [rax], 1
            }
            // sys_clone(clone_vm|clone_fs|clone_files|clone_sighand|clone_thread = 0x10f00, child_stack=tcb, 0, 0, 0)
            emit8(code, 0xBF); emit32(code, 0x00010F00);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xDE); // rsi = tcb
            emit8(code, 0x31); emit8(code, 0xD2);
            emit8(code, 0x45); emit8(code, 0x31); emit8(code, 0xD2);
            emit8(code, 0x45); emit8(code, 0x31); emit8(code, 0xC0);
            emit8(code, 0xB8); emit32(code, 56); // sys_clone
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC0);
            emit8(code, 0x74); std::size_t is_child = code.size(); emit8(code, 0);
            // parent: return tcb (rbx)
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xD8);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0x5B); emit8(code, 0xC3);

            // child: rsp == tcb! call start_fn(param), signal done_futex, sys_exit(60)
            patch8(code, is_child, "clone child");
            emit8(code, 0x48); emit8(code, 0x8B); emit8(code, 0x4C); emit8(code, 0x24); emit8(code, 0x10); // rcx = param
            emit8(code, 0x48); emit8(code, 0x8B); emit8(code, 0x44); emit8(code, 0x24); emit8(code, 0x08); // rax = start_fn
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x28); // shadow + align
            emit8(code, 0xFF); emit8(code, 0xD0); // call rax
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC4); emit8(code, 0x28);
            emit8(code, 0xB8); emit32(code, 1);
            emit8(code, 0x87); emit8(code, 0x04); emit8(code, 0x24); // xchg [rsp], eax (done=1)
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE7); // rdi = tcb
            emit8(code, 0xBE); emit32(code, 1); // futex_wake
            emit8(code, 0xBA); emit32(code, 0x7FFFFFFF);
            emit8(code, 0xB8); emit32(code, 202); // sys_futex
            emit8(code, 0x0F); emit8(code, 0x05);
            emit8(code, 0x31); emit8(code, 0xFF);
            emit8(code, 0xB8); emit32(code, 60); // sys_exit (thread only!)
            emit8(code, 0x0F); emit8(code, 0x05);
        }

        // 24. addvectoredexceptionhandler -> installs linux signal handlers
        std::uint64_t fn_add_veh = addr_here();
        emit_install_signal_handlers(code);

        // 25. raiseexception(rcx=code) -> triggers sigsegv via null read (caught by healing handler)
        std::uint64_t fn_raise_ex = addr_here();
        emit8(code, 0x31); emit8(code, 0xC0); // xor eax, eax
        emit8(code, 0x8B); emit8(code, 0x00); // mov eax, [rax] (sigsegv)
        emit8(code, 0xC3);

        // 26. getcurrentthreadid() -> sys_gettid(186)
        std::uint64_t fn_get_tid = addr_here();
        emit8(code, 0xB8); emit32(code, 186); // sys_gettid
        emit8(code, 0x0F); emit8(code, 0x05);
        emit8(code, 0xC3);

        // 27. localalloc(rcx=flags, rdx=bytes) -> heapalloc(1, 8, rdx)
        std::uint64_t fn_local_alloc = addr_here();
        emit8(code, 0x49); emit8(code, 0x89); emit8(code, 0xD0); // mov r8, rdx
        emit8(code, 0xBA); emit32(code, 8);                      // mov edx, heap_zero_memory
        emit8(code, 0xB9); emit32(code, 1);                      // mov ecx, 1
        {
            std::int32_t rel = checked_rel32(
                static_cast<std::int64_t>(fn_heap_alloc) - static_cast<std::int64_t>(addr_here() + 5), "local alloc jmp");
            emit8(code, 0xE9); emit32(code, static_cast<std::uint32_t>(rel));
        }

        // 28. localfree(rcx=ptr) -> heapfree(1, 0, rcx); return 0
        std::uint64_t fn_local_free = addr_here();
        emit8(code, 0x49); emit8(code, 0x89); emit8(code, 0xC8); // mov r8, rcx
        emit8(code, 0x31); emit8(code, 0xD2);                    // xor edx, edx
        emit8(code, 0xB9); emit32(code, 1);                      // mov ecx, 1
        {
            std::int32_t rel = checked_rel32(
                static_cast<std::int64_t>(fn_heap_free) - static_cast<std::int64_t>(addr_here() + 5), "local free call");
            emit8(code, 0xE8); emit32(code, static_cast<std::uint32_t>(rel));
        }
        emit8(code, 0x31); emit8(code, 0xC0); // return 0 (null = success for localfree)
        emit8(code, 0xC3);

        // 29. fn_libc_boot: _start jumps here to initialize glibc via __libc_start_main
        std::uint64_t fn_libc_boot = addr_here();
        {
            emit8(code, 0x31); emit8(code, 0xED);                         // xor ebp, ebp
            emit8(code, 0x49); emit8(code, 0x89); emit8(code, 0xD1);      // mov r9, rdx (rtld_fini)
            emit8(code, 0x5E);                                            // pop rsi (argc)
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE2);      // mov rdx, rsp (argv)
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xE4); emit8(code, 0xF0); // and rsp, -16
            emit8(code, 0x48); emit8(code, 0xBF); emit64(code, IMAGE_BASE + TEXT_RVA + 8); // movabs rdi, sable_main_trampoline
            emit8(code, 0x31); emit8(code, 0xC9);                         // xor ecx, ecx (init)
            emit8(code, 0x45); emit8(code, 0x31); emit8(code, 0xC0);      // xor r8d, r8d (fini)
            emit8(code, 0x50);                                            // push rax (align)
            emit8(code, 0x54);                                            // push rsp (stack_end)
            emit8(code, 0x48); emit8(code, 0xB8); emit64(code, IMAGE_BASE + data_rva + GOT_LIBC_START_MAIN);
            emit8(code, 0xFF); emit8(code, 0x10);                         // call [rax]
            emit8(code, 0xF4);                                            // hlt
        }

        // 30. fn_alloc_rwx_thunk(rcx=size) -> returns executable RWX buffer (Win64 ABI)
        std::uint64_t fn_alloc_rwx_thunk = addr_here();
        {
            emit8(code, 0x53); emit8(code, 0x57); emit8(code, 0x56);      // push rbx; push rdi; push rsi
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCB);      // mov rbx, rcx (size)
            emit8(code, 0x48); emit8(code, 0xBE); emit64(code, IMAGE_BASE + data_rva + THUNK_POOL_OFFSET); // movabs rsi, &pool
            emit8(code, 0x48); emit8(code, 0x8B); emit8(code, 0x06);      // mov rax, [rsi] (cur)
            emit8(code, 0x48); emit8(code, 0x8D); emit8(code, 0x14); emit8(code, 0x18); // lea rdx, [rax+rbx]
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC0);      // test rax, rax
            emit8(code, 0x74); std::size_t jz_mmap = code.size(); emit8(code, 0);
            emit8(code, 0x48); emit8(code, 0x3B); emit8(code, 0x56); emit8(code, 0x08); // cmp rdx, [rsi+8]
            emit8(code, 0x76); std::size_t jbe_ok = code.size(); emit8(code, 0);
            patch8(code, jz_mmap, "thunk mmap");
            // sys_mmap(0, 65536, PROT_RWX=7, MAP_PRIVATE|MAP_ANON=0x22, -1, 0)
            emit8(code, 0x31); emit8(code, 0xFF);                         // xor edi, edi
            emit8(code, 0x48); emit8(code, 0xC7); emit8(code, 0xC6); emit32(code, 65536); // mov rsi_tmp? wait rsi holds pool!
            // oops: use r12 to preserve pool pointer!
            code.resize(code.size() - 9);
            emit8(code, 0x49); emit8(code, 0x89); emit8(code, 0xF3);      // mov r11, rsi -> wait syscall clobbers r11! use rbp!
            code.resize(code.size() - 3);
            emit8(code, 0x55);                                            // push rbp
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xF5);      // mov rbp, rsi
            emit8(code, 0x31); emit8(code, 0xFF);                         // xor edi, edi (addr=0)
            emit8(code, 0xBE); emit32(code, 65536);                       // mov esi, 65536 (len)
            emit8(code, 0xBA); emit32(code, 7);                           // mov edx, 7 (PROT_R|W|X)
            emit8(code, 0x41); emit8(code, 0xBA); emit32(code, 0x22);     // mov r10d, 0x22 (MAP_PRIVATE|MAP_ANON)
            emit8(code, 0x49); emit8(code, 0xC7); emit8(code, 0xC0); emit32(code, 0xFFFFFFFF); // mov r8, -1
            emit8(code, 0x45); emit8(code, 0x31); emit8(code, 0xC9);      // xor r9d, r9d
            emit8(code, 0xB8); emit32(code, 9);                           // mov eax, 9 (sys_mmap)
            emit8(code, 0x0F); emit8(code, 0x05);                         // syscall
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xEE);      // mov rsi, rbp
            emit8(code, 0x5D);                                            // pop rbp
            emit8(code, 0x48); emit8(code, 0x8D); emit8(code, 0x88); emit32(code, 65536); // lea rcx, [rax+65536]
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x4E); emit8(code, 0x08);   // mov [rsi+8], rcx
            emit8(code, 0x48); emit8(code, 0x8D); emit8(code, 0x14); emit8(code, 0x18);   // lea rdx, [rax+rbx]
            patch8(code, jbe_ok, "thunk pool ok");
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x16);      // mov [rsi], rdx
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0x5B); emit8(code, 0xC3);
        }

        // 31. fn_wrap_sysv_fn(rcx=raw_sysv_fn) -> Win64-callable trampoline (up to 12 int/ptr args + xmm0..3)
        std::uint64_t fn_wrap_sysv_fn = addr_here();
        {
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC9);      // test rcx, rcx
            emit8(code, 0x75); std::size_t jnz_ok = code.size(); emit8(code, 0);
            emit8(code, 0x31); emit8(code, 0xC0); emit8(code, 0xC3);      // xor eax, eax; ret
            patch8(code, jnz_ok, "wrap_sysv_fn nonnull");

            emit8(code, 0x53); emit8(code, 0x57); emit8(code, 0x56);      // push rbx; push rdi; push rsi
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCB);      // mov rbx, rcx (target_fn)
            emit8(code, 0xB9); emit32(code, 384);                         // mov ecx, 256
            emit_call_local(code, static_cast<std::size_t>(fn_alloc_rwx_thunk - (IMAGE_BASE + TEXT_RVA)), "alloc sysv thunk");
            // rax = thunk buffer; copy template bytes via inline data + patch target_fn
            static const std::uint8_t tmpl_pre[] = {
                0x55,                                       // push rbp
                0x48, 0x89, 0xE5,                           // mov rbp, rsp
                0x57, 0x56,                                 // push rdi; push rsi
                0x48, 0x81, 0xEC, 0xE0, 0x00, 0x00, 0x00,   // sub rsp, 0xE0
                // save xmm6..xmm15 at [rsp+0x40..0xDF]
                0x0F, 0x11, 0x74, 0x24, 0x40,
                0x0F, 0x11, 0x7C, 0x24, 0x50,
                0x44, 0x0F, 0x11, 0x44, 0x24, 0x60,
                0x44, 0x0F, 0x11, 0x4C, 0x24, 0x70,
                0x44, 0x0F, 0x11, 0x94, 0x24, 0x80, 0x00, 0x00, 0x00,
                0x44, 0x0F, 0x11, 0x9C, 0x24, 0x90, 0x00, 0x00, 0x00,
                0x44, 0x0F, 0x11, 0xA4, 0x24, 0xA0, 0x00, 0x00, 0x00,
                0x44, 0x0F, 0x11, 0xAC, 0x24, 0xB0, 0x00, 0x00, 0x00,
                0x44, 0x0F, 0x11, 0xB4, 0x24, 0xC0, 0x00, 0x00, 0x00,
                0x44, 0x0F, 0x11, 0xBC, 0x24, 0xD0, 0x00, 0x00, 0x00,
                // copy stack args a6..a11 from [rbp+0x40..0x68] to [rsp+0x00..0x28]
                0x48, 0x8B, 0x45, 0x40, 0x48, 0x89, 0x04, 0x24,
                0x48, 0x8B, 0x45, 0x48, 0x48, 0x89, 0x44, 0x24, 0x08,
                0x48, 0x8B, 0x45, 0x50, 0x48, 0x89, 0x44, 0x24, 0x10,
                0x48, 0x8B, 0x45, 0x58, 0x48, 0x89, 0x44, 0x24, 0x18,
                0x48, 0x8B, 0x45, 0x60, 0x48, 0x89, 0x44, 0x24, 0x20,
                0x48, 0x8B, 0x45, 0x68, 0x48, 0x89, 0x44, 0x24, 0x28,
                // Win64 -> SysV register args
                0x48, 0x89, 0xCF,                           // mov rdi, rcx
                0x48, 0x89, 0xD6,                           // mov rsi, rdx
                0x4C, 0x89, 0xC2,                           // mov rdx, r8
                0x4C, 0x89, 0xC9,                           // mov rcx, r9
                0x4C, 0x8B, 0x45, 0x30,                     // mov r8, [rbp+0x30]
                0x4C, 0x8B, 0x4D, 0x38,                     // mov r9, [rbp+0x38]
                0xB8, 0x04, 0x00, 0x00, 0x00,               // mov eax, 4
                0x49, 0xBA                                  // movabs r10, imm64 (8 bytes follow)
            };
            static const std::uint8_t tmpl_post[] = {
                0x41, 0xFF, 0xD2,                           // call r10
                // restore xmm6..xmm15
                0x0F, 0x10, 0x74, 0x24, 0x40,
                0x0F, 0x10, 0x7C, 0x24, 0x50,
                0x44, 0x0F, 0x10, 0x44, 0x24, 0x60,
                0x44, 0x0F, 0x10, 0x4C, 0x24, 0x70,
                0x44, 0x0F, 0x10, 0x94, 0x24, 0x80, 0x00, 0x00, 0x00,
                0x44, 0x0F, 0x10, 0x9C, 0x24, 0x90, 0x00, 0x00, 0x00,
                0x44, 0x0F, 0x10, 0xA4, 0x24, 0xA0, 0x00, 0x00, 0x00,
                0x44, 0x0F, 0x10, 0xAC, 0x24, 0xB0, 0x00, 0x00, 0x00,
                0x44, 0x0F, 0x10, 0xB4, 0x24, 0xC0, 0x00, 0x00, 0x00,
                0x44, 0x0F, 0x10, 0xBC, 0x24, 0xD0, 0x00, 0x00, 0x00,
                0x48, 0x81, 0xC4, 0xE0, 0x00, 0x00, 0x00,   // add rsp, 0xE0
                0x5E, 0x5F, 0x5D, 0xC3                      // pop rsi; pop rdi; pop rbp; ret
            };
            // copy tmpl_pre
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xC7); // mov rdi, rax
            emit8(code, 0xE8); emit32(code, static_cast<std::uint32_t>(sizeof(tmpl_pre)));
            for (std::uint8_t b : tmpl_pre) emit8(code, b);
            emit8(code, 0x5E);                                       // pop rsi
            emit8(code, 0xB9); emit32(code, static_cast<std::uint32_t>(sizeof(tmpl_pre)));
            emit8(code, 0xF3); emit8(code, 0xA4);                    // rep movsb
            // store 8-byte target_fn (rbx)
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x1F); // mov [rdi], rbx
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC7); emit8(code, 8); // add rdi, 8
            // copy tmpl_post
            emit8(code, 0xE8); emit32(code, static_cast<std::uint32_t>(sizeof(tmpl_post)));
            for (std::uint8_t b : tmpl_post) emit8(code, b);
            emit8(code, 0x5E);                                       // pop rsi
            emit8(code, 0xB9); emit32(code, static_cast<std::uint32_t>(sizeof(tmpl_post)));
            emit8(code, 0xF3); emit8(code, 0xA4);                    // rep movsb
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0x5B); emit8(code, 0xC3);
        }

        // 32. fn_wrap_sysv_callback(rcx=sable_win64_fn) -> SysV-callable trampoline
        std::uint64_t fn_wrap_sysv_callback = addr_here();
        {
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC9);
            emit8(code, 0x75); std::size_t jnz_ok = code.size(); emit8(code, 0);
            emit8(code, 0x31); emit8(code, 0xC0); emit8(code, 0xC3);
            patch8(code, jnz_ok, "wrap_cb nonnull");

            emit8(code, 0x53); emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCB); // mov rbx, rcx
            emit8(code, 0xB9); emit32(code, 128);
            emit_call_local(code, static_cast<std::size_t>(fn_alloc_rwx_thunk - (IMAGE_BASE + TEXT_RVA)), "alloc cb thunk");
            static const std::uint8_t cb_pre[] = {
                0x55,                                 // push rbp
                0x48, 0x89, 0xE5,                     // mov rbp, rsp
                0x53,                                 // push rbx
                0x41, 0x54,                           // push r12
                0x41, 0x55,                           // push r13
                0x41, 0x56,                           // push r14
                0x41, 0x57,                           // push r15
                0x48, 0x83, 0xEC, 0x48,               // sub rsp, 0x48 (5*8 + 0x48 = 0x70, 16B aligned!)
                0x4C, 0x89, 0x44, 0x24, 0x20,         // mov [rsp+0x20], r8
                0x4C, 0x89, 0x4C, 0x24, 0x28,         // mov [rsp+0x28], r9
                0x48, 0x8B, 0x45, 0x10,               // mov rax, [rbp+0x10]
                0x48, 0x89, 0x44, 0x24, 0x30,         // mov [rsp+0x30], rax
                0x48, 0x8B, 0x45, 0x18,               // mov rax, [rbp+0x18]
                0x48, 0x89, 0x44, 0x24, 0x38,         // mov [rsp+0x38], rax
                0x49, 0x89, 0xC9,                     // mov r9, rcx
                0x49, 0x89, 0xD0,                     // mov r8, rdx
                0x48, 0x89, 0xF2,                     // mov rdx, rsi
                0x48, 0x89, 0xF9,                     // mov rcx, rdi
                0x48, 0xB8                            // movabs rax, imm64
            };
            static const std::uint8_t cb_post[] = {
                0xFF, 0xD0,                           // call rax
                0x48, 0x83, 0xC4, 0x48,               // add rsp, 0x48
                0x41, 0x5F,                           // pop r15
                0x41, 0x5E,                           // pop r14
                0x41, 0x5D,                           // pop r13
                0x41, 0x5C,                           // pop r12
                0x5B,                                 // pop rbx
                0x5D, 0xC3                            // pop rbp; ret
            };
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xC7);
            emit8(code, 0xE8); emit32(code, static_cast<std::uint32_t>(sizeof(cb_pre)));
            for (std::uint8_t b : cb_pre) emit8(code, b);
            emit8(code, 0x5E);
            emit8(code, 0xB9); emit32(code, static_cast<std::uint32_t>(sizeof(cb_pre)));
            emit8(code, 0xF3); emit8(code, 0xA4);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0x1F);
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC7); emit8(code, 8);
            emit8(code, 0xE8); emit32(code, static_cast<std::uint32_t>(sizeof(cb_post)));
            for (std::uint8_t b : cb_post) emit8(code, b);
            emit8(code, 0x5E);
            emit8(code, 0xB9); emit32(code, static_cast<std::uint32_t>(sizeof(cb_post)));
            emit8(code, 0xF3); emit8(code, 0xA4);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0x5B); emit8(code, 0xC3);
        }

        // 33. fn_raw_dlsym(rcx=handle, rdx=name) -> raw dlsym pointer (unwrapped)
        std::uint64_t fn_raw_dlsym = addr_here();
        {
            emit8(code, 0x55); emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE5); // push rbp; mov rbp, rsp
            emit8(code, 0x57); emit8(code, 0x56);                                       // push rdi; push rsi
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xE4); emit8(code, 0xF0); // and rsp, -16
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF);                    // mov rdi, rcx
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xD6);                    // mov rsi, rdx
            emit8(code, 0x48); emit8(code, 0xB8); emit64(code, IMAGE_BASE + data_rva + GOT_DLSYM);
            emit8(code, 0xFF); emit8(code, 0x10);                                       // call [rax]
            emit8(code, 0x48); emit8(code, 0x8D); emit8(code, 0x65); emit8(code, 0xF0); // lea rsp, [rbp-16]
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0x5D); emit8(code, 0xC3);
        }

        // 34. fn_dlerror() -> const char*
        std::uint64_t fn_dlerror = addr_here();
        {
            emit8(code, 0x55); emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE5);
            emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xE4); emit8(code, 0xF0);
            emit8(code, 0x48); emit8(code, 0xB8); emit64(code, IMAGE_BASE + data_rva + GOT_DLERROR);
            emit8(code, 0xFF); emit8(code, 0x10);
            emit8(code, 0x48); emit8(code, 0x8D); emit8(code, 0x65); emit8(code, 0xF0);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0x5D); emit8(code, 0xC3);
        }

        // 35. fn_load_library(rcx=name) -> returns 1 for null/"kernel32.dll", else dlopen(name, RTLD_LAZY=1)
        std::uint64_t fn_load_library = addr_here();
        {
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC9); // test rcx, rcx
            emit8(code, 0x75); std::size_t jnz_name = code.size(); emit8(code, 0);
            emit8(code, 0xB8); emit32(code, 1); emit8(code, 0xC3);   // mov eax, 1; ret
            patch8(code, jnz_name, "loadlib nonnull");
            // check if "kernel32.dll"
            emit8(code, 0x57); emit8(code, 0x56);
            static const char k32[] = "kernel32.dll";
            emit8(code, 0xE8); emit32(code, static_cast<std::uint32_t>(sizeof(k32)));
            for (std::size_t i = 0; i < sizeof(k32); ++i) emit8(code, static_cast<std::uint8_t>(k32[i]));
            emit8(code, 0x5E);                                       // pop rsi
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF); // mov rdi, rcx
            std::size_t kloop = code.size();
            emit8(code, 0x8A); emit8(code, 0x06);                    // mov al, [rsi]
            emit8(code, 0x3A); emit8(code, 0x07);                    // cmp al, [rdi]
            emit8(code, 0x75); std::size_t kneq = code.size(); emit8(code, 0);
            emit8(code, 0x84); emit8(code, 0xC0);                    // test al, al
            emit8(code, 0x74); std::size_t keq = code.size(); emit8(code, 0);
            emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6); // inc rsi
            emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC7); // inc rdi
            emit8(code, 0xEB); emit8(code, static_cast<std::uint8_t>(checked_rel8(
                static_cast<std::int64_t>(kloop) - static_cast<std::int64_t>(code.size() + 1), "k32 loop")));
            patch8(code, keq, "k32 eq");
            emit8(code, 0x5E); emit8(code, 0x5F);
            emit8(code, 0xB8); emit32(code, 1); emit8(code, 0xC3);   // return 1
            patch8(code, kneq, "k32 neq");
            emit8(code, 0x5E); emit8(code, 0x5F);

            // call dlopen(rcx, RTLD_LAZY=1)
            emit8(code, 0x55); emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE5);
            emit8(code, 0x57); emit8(code, 0x56);
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xE4); emit8(code, 0xF0);
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xCF); // mov rdi, rcx
            emit8(code, 0xBE); emit32(code, 1);                      // mov esi, RTLD_LAZY (1)
            emit8(code, 0x48); emit8(code, 0xB8); emit64(code, IMAGE_BASE + data_rva + GOT_DLOPEN);
            emit8(code, 0xFF); emit8(code, 0x10);                    // call [rax]
            emit8(code, 0x48); emit8(code, 0x8D); emit8(code, 0x65); emit8(code, 0xF0);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0x5D); emit8(code, 0xC3);
        }

        // 36. getprocaddress(rcx=module, rdx=name):
        //     if module == 1 -> resolves Win32 compat shims + Sable FFI helpers
        //     else -> dlsym(module, name) wrapped in Win64->SysV trampoline
        std::uint64_t fn_get_proc = addr_here();
        {
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xD2); // test rdx, rdx
            emit8(code, 0x75); std::size_t jnz_name = code.size(); emit8(code, 0);
            emit8(code, 0x31); emit8(code, 0xC0); emit8(code, 0xC3);
            patch8(code, jnz_name, "getproc name nonnull");

            // if rcx != 1 && rcx != 0 -> dynamic dlsym + wrap
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xF9); emit8(code, 1); // cmp rcx, 1
            emit8(code, 0x74); std::size_t je_compat = code.size(); emit8(code, 0);
            emit8(code, 0x48); emit8(code, 0x85); emit8(code, 0xC9); // test rcx, rcx
            emit8(code, 0x74); std::size_t je_compat2 = code.size(); emit8(code, 0);

            // call fn_raw_dlsym(rcx, rdx), then wrap in Win64->SysV thunk
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x28);
            emit_call_local(code, static_cast<std::size_t>(fn_raw_dlsym - (IMAGE_BASE + TEXT_RVA)), "getproc dlsym");
            emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xC1); // mov rcx, rax
            emit_call_local(code, static_cast<std::size_t>(fn_wrap_sysv_fn - (IMAGE_BASE + TEXT_RVA)), "getproc wrap");
            emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xC4); emit8(code, 0x28);
            emit8(code, 0xC3);

            patch8(code, je_compat, "getproc compat");
            patch8(code, je_compat2, "getproc compat0");

            emit8(code, 0x57); emit8(code, 0x56); // push rdi; push rsi
            struct CompatEntry { const char* name; std::uint64_t target; };
            std::array<CompatEntry, 23> compat_entries{{
                {"GetStdHandle",          fn_getstd},
                {"ReadFile",              fn_read_file},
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
                {"GetLastError",          stub_ret0},
                {"GetCurrentProcess",     stub_ret1},
                {"FreeConsole",           stub_ret1},
                {"SableWrapSysVFn",       fn_wrap_sysv_fn},
                {"SableWrapSysVCallback", fn_wrap_sysv_callback},
                {"SableRawProc",          fn_raw_dlsym},
                {"SableDlError",          fn_dlerror},
            }};

            std::vector<std::size_t> matched_jmps;
            for (const auto& entry : compat_entries) {
                std::size_t nlen = std::strlen(entry.name) + 1;
                emit8(code, 0xE8); emit32(code, static_cast<std::uint32_t>(nlen));
                for (std::size_t i = 0; i < nlen; ++i) {
                    emit8(code, static_cast<std::uint8_t>(entry.name[i]));
                }
                emit8(code, 0x5E); // pop rsi
                emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xD7); // mov rdi, rdx
                std::size_t cmp_loop = code.size();
                emit8(code, 0x8A); emit8(code, 0x06);
                emit8(code, 0x3A); emit8(code, 0x07);
                emit8(code, 0x75); std::size_t neq = code.size(); emit8(code, 0);
                emit8(code, 0x84); emit8(code, 0xC0);
                emit8(code, 0x74); std::size_t eq_done = code.size(); emit8(code, 0);
                emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC6);
                emit8(code, 0x48); emit8(code, 0xFF); emit8(code, 0xC7);
                emit8(code, 0xEB); emit8(code, static_cast<std::uint8_t>(checked_rel8(
                    static_cast<std::int64_t>(cmp_loop) - static_cast<std::int64_t>(code.size() + 1), "strcmp loop")));
                patch8(code, eq_done, "strcmp eq");
                emit8(code, 0x48); emit8(code, 0xB8); emit64(code, entry.target);
                emit8(code, 0xE9); matched_jmps.push_back(code.size()); emit32(code, 0);
                patch8(code, neq, "strcmp neq");
            }

            emit8(code, 0x31); emit8(code, 0xC0);
            for (auto j : matched_jmps) patch32(code, j);
            emit8(code, 0x5E); emit8(code, 0x5F); emit8(code, 0xC3);
        }

        // populate all slots (store fn_libc_boot in a known slot or pass via out param;
        // we reuse shim_addrs[iat_idx::AllocConsole] temporarily? No, fn_libc_boot is right at rt_shims_offset?
        // Even better: store fn_libc_boot in a member/out param — or put fn_libc_boot FIRST in build_runtime_shims
        // so its offset is always layout.rt_shims_offset! Let's verify: we'll jump to fn_libc_boot_off via shim_addrs?
        // Actually fn_libc_boot is the VERY FIRST shim if we emit it at the start, or we just pass fn_libc_boot_addr!)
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
        shim_addrs[iat_idx::LoadLibraryA] = fn_load_library;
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
        shim_addrs[iat_idx::GetLastError] = stub_ret0;
        shim_addrs[iat_idx::GetCurrentProcess] = stub_ret1;
        shim_addrs[iat_idx::FreeConsole] = stub_ret1;
        return fn_libc_boot;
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

        // _start (0x00..0x07): jump to fn_libc_boot (patched after build_runtime_shims)
        emit8(code, 0xE9);
        std::size_t start_jmp_patch = code.size();
        emit32(code, 0);
        emit8(code, 0x90); emit8(code, 0x90); emit8(code, 0x90); // pad to +0x08

        // +0x08: sable_main_trampoline (called by __libc_start_main with SysV ABI)
        emit8(code, 0x55);                                                 // push rbp
        emit8(code, 0x48); emit8(code, 0x89); emit8(code, 0xE5);           // mov rbp, rsp
        emit8(code, 0x48); emit8(code, 0x83); emit8(code, 0xEC); emit8(code, 0x20); // sub rsp, 0x20 (16B aligned + Win64 shadow)

        if (healing_mode != ast::HealingMode::Off) {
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
        // return eax to __libc_start_main
        emit8(code, 0xC9); // leave
        emit8(code, 0xC3); // ret
        if (code.size() > ENTRY_SIZE) fail_slot_overflow("ELF _start", code.size(), ENTRY_SIZE);
        while (code.size() < PRINT_OFFSET) emit8(code, 0xCC);

        // print_impl
        std::size_t print_start = code.size();
        build_print_impl(code);
        if (code.size() - print_start > PRINT_SIZE) fail_slot_overflow("ELF print_impl", code.size() - print_start, PRINT_SIZE);
        while (code.size() < SET_TITLE_OFFSET) emit8(code, 0xCC);

        // set_title_impl
        emit8(code, 0xC3);
        while (code.size() < ALLOC_CONSOLE_OFFSET) emit8(code, 0xCC);

        // alloc_console_impl
        emit8(code, 0xB8); emit32(code, 1); emit8(code, 0xC3);
        while (code.size() < PRINT_HEX_OFFSET) emit8(code, 0xCC);

        // print_hex_impl
        std::size_t hex_start = code.size();
        build_print_hex_impl(code);
        if (code.size() - hex_start > PRINT_HEX_SIZE) fail_slot_overflow("ELF print_hex_impl", code.size() - hex_start, PRINT_HEX_SIZE);
        while (code.size() < CRASH_HANDLER_OFFSET) emit8(code, 0xCC);

        // crash handler (linux signal handler + auto-healing)
        std::size_t crash_start = code.size();
        if (healing_mode != ast::HealingMode::Off) {
            build_crash_handler(code, user_code_offset, user_code.size(), srcmap_rva, src_rva, data_rva, healing_mode);
        } else {
            // release mode minimal stub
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

        // linux syscall runtime shims
        std::size_t shims_start = code.size();
        std::uint64_t fn_libc_boot_va = build_runtime_shims(code, data_rva, shim_addrs);
        {
            std::int32_t boot_rel = checked_rel32(
                static_cast<std::int64_t>(fn_libc_boot_va) - static_cast<std::int64_t>(IMAGE_BASE + TEXT_RVA + start_jmp_patch + 4),
                "ELF _start jmp libc_boot");
            code[start_jmp_patch + 0] = static_cast<std::uint8_t>(boot_rel & 0xFF);
            code[start_jmp_patch + 1] = static_cast<std::uint8_t>((boot_rel >> 8) & 0xFF);
            code[start_jmp_patch + 2] = static_cast<std::uint8_t>((boot_rel >> 16) & 0xFF);
            code[start_jmp_patch + 3] = static_cast<std::uint8_t>((boot_rel >> 24) & 0xFF);
        }
        if (code.size() - shims_start != layout.rt_shims_size) {
            throw std::logic_error("ELF runtime shim size changed between layout and final emission");
        }
        while (code.size() < user_code_offset) emit8(code, 0xCC);

        // user code
        code.insert(code.end(), user_code.begin(), user_code.end());
        return code;
    }
};

} // namespace sable::elf

#endif // sable_backend_linux
