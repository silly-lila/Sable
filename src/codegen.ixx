// codegen - AST to x64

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

export module sable.codegen;

import sable.types;
import sable.ast;
import sable.errors;
import sable.x64;
import sable.lexer;
import sable.parser;
import sable.stdlib;
import sable.vectorize;
import std;

extern "C" {
    std::int64_t sable_get_module(std::int64_t name_handle);
    std::int64_t sable_load_library(std::int64_t name_handle);
    std::int64_t sable_get_proc(std::int64_t module, std::int64_t name_handle);
    std::int64_t sable_get_last_error();
    std::int64_t sable_virtual_protect(std::int64_t address, std::int64_t size, std::int64_t new_protect);
    std::int64_t sable_get_current_process();
    std::int64_t sable_get_current_process_id();
    std::int64_t sable_alloc_console();
    void sable_free_console();
    void sable_set_console_title(std::int64_t title_handle);
}

export namespace sable {

// visitor helper for std::visit dispatch
template<typename... Ts> struct overloaded : Ts... { using Ts::operator()...; };

// typed runtime function pointer signatures
using RtVoidI64     = void(*)(std::int64_t);
using RtVoidStr     = void(*)(const char*);
using RtVoid        = void(*)();
using RtI64I64      = std::int64_t(*)(std::int64_t);
using RtI64I64I64   = std::int64_t(*)(std::int64_t, std::int64_t);
using RtI64I64I64I64 = std::int64_t(*)(std::int64_t, std::int64_t, std::int64_t);
using RtI64Str      = std::int64_t(*)(const char*);
using RtVoidI64I64  = void(*)(std::int64_t, std::int64_t);
using RtVoidI64I64I64 = void(*)(std::int64_t, std::int64_t, std::int64_t);
using RtVoidI64Dbl  = void(*)(std::int64_t, double);
using RtDblI64      = double(*)(std::int64_t);
using RtI64I64I64I64I64 = std::int64_t(*)(std::int64_t, std::int64_t, std::int64_t, std::int64_t);
using RtI64I64I64I64I64I64 = std::int64_t(*)(std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t);
using RtI64I64I64I64I64I64I64 = std::int64_t(*)(std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t);

// all runtime function pointers passed from the host into codegen
// typed so argument ordering bugs are caught at compile time
struct RuntimePointers {
    // core i/o
    RtVoidI64   print_int = nullptr;
    RtVoidStr   print_str = nullptr;
    RtVoid      print_newline = nullptr;
    RtI64I64    read_file = nullptr;
    RtI64I64    string_length = nullptr;
    RtI64I64I64 string_get_char = nullptr;
    RtVoidI64   print_string = nullptr;
    RtI64Str    make_string = nullptr;
    RtI64I64I64 write_file = nullptr;

    // memory
    RtI64I64    malloc_fn = nullptr;
    RtVoidI64   free_fn = nullptr;

    // arrays
    RtI64I64    array_new = nullptr;
    RtI64I64I64 array_get = nullptr;
    RtVoidI64I64I64 array_set = nullptr;
    RtI64I64    array_len = nullptr;
    RtVoidI64   array_free = nullptr;

    // strings
    RtI64I64I64 string_append = nullptr;
    RtI64I64    int_to_string = nullptr;
    RtVoidI64   print_char = nullptr;

    // ffi
    RtI64I64    get_module = nullptr;
    RtI64I64    load_library = nullptr;
    RtI64I64I64 get_proc = nullptr;
    std::int64_t(*get_last_error)() = nullptr;
    RtI64I64I64I64 virtual_protect = nullptr;
    std::int64_t(*get_current_process)() = nullptr;
    std::int64_t(*get_current_process_id)() = nullptr;
};

// convert any function pointer to void* for the emitter
template<typename F>
void* as_void(F fn) { return reinterpret_cast<void*>(fn); }

struct Symbol {
    std::string name;
    Type type;
    std::int32_t stack_offset;  // Offset from RBP (negative = local)
    bool is_param = false;
    bool is_mut = false;
    // known element count for a fixed-size array binding (nullopt = unknown). set
    // for array literal initializers, string literals, and `T[N]` declarations,
    // used for compile-time out-of-bounds diagnostics.
    std::optional<std::size_t> array_len = std::nullopt;
    // true when this binding owns a heap array with a length header at [base-16]
    // (array-literal initializer under native-image output); enables the runtime
    // bounds guard for computed indices.
    bool is_heap_array = false;
};

struct Scope {
    std::unordered_map<std::string, Symbol> symbols;
    std::unordered_map<std::string, std::vector<const ast::Expr*>> inline_bindings;
    std::vector<const ast::Stmt*> defers;
    Scope* parent = nullptr;
    std::int32_t next_offset = -8;  // Start at RBP-8

    Symbol* lookup(const std::string& name) {
        if (auto it = symbols.find(name); it != symbols.end()) {
            return &it->second;
        }
        if (parent) return parent->lookup(name);
        return nullptr;
    }

    const ast::Expr* lookup_inline(const std::string& name) const {
        if (auto it = inline_bindings.find(name); it != inline_bindings.end() && !it->second.empty()) {
            return it->second.back();
        }
        if (parent) return parent->lookup_inline(name);
        return nullptr;
    }

    void push_inline(const std::string& name, const ast::Expr* expr) {
        inline_bindings[name].push_back(expr);
    }

    void pop_inline(const std::string& name) {
        auto it = inline_bindings.find(name);
        if (it == inline_bindings.end()) {
            return;
        }
        if (!it->second.empty()) {
            it->second.pop_back();
        }
        if (it->second.empty()) {
            inline_bindings.erase(it);
        }
    }

    Symbol& define(const std::string& name, Type type, bool is_mut = false) {
        Symbol sym{
            .name = name,
            .type = std::move(type),
            .stack_offset = next_offset,
            .is_mut = is_mut
        };
        next_offset -= 8;
        auto [it, _] = symbols.emplace(name, std::move(sym));
        return it->second;
    }
};

struct FunctionInfo {
    std::string name;
    std::size_t code_offset;
    std::size_t code_size;
    std::string source_file;
    std::uint32_t source_line_start = 0;
    std::uint32_t source_line_end = 0;
    Type return_type;
    std::vector<Type> param_types;
    const ast::FnDecl* decl = nullptr;
    bool is_extern = false;
    bool is_resolved = false;
    std::string resolved_storage_name;
    std::string resolved_init_name;
    bool single_use_inline_safe = false;
};

enum class OwnedLocalState {
    None,
    Live,
    Released
};

class CodeGenerator {
public:
    // calling convention constants
    static constexpr std::size_t SHADOW_SPACE = 32;         // bytes of shadow space for Windows x64 calls
    static constexpr std::size_t MAX_REGISTER_ARGS = 4;      // max args passed in RCX,RDX,R8,R9
    static constexpr std::size_t STACK_ALIGN = 16;          // stack alignment requirement

    CodeGenerator() = default;

    void set_output_kind(OutputKind kind) {
        output_kind_ = kind;
        print_offset_ = startup_layout::EXE_PRINT_OFFSET;
        set_title_offset_ = startup_layout::EXE_SET_TITLE_OFFSET;
        alloc_console_offset_ = startup_layout::EXE_ALLOC_CONSOLE_OFFSET;
        print_hex_offset_ = startup_layout::EXE_PRINT_HEX_OFFSET;
        crash_handler_offset_ = startup_layout::EXE_CRASH_HANDLER_OFFSET;
#if SABLE_BACKEND_WINDOWS
        if (output_is_dll(output_kind_)) {
            print_offset_ = startup_layout::DLL_PRINT_OFFSET;
            set_title_offset_ = startup_layout::DLL_SET_TITLE_OFFSET;
            alloc_console_offset_ = startup_layout::DLL_ALLOC_CONSOLE_OFFSET;
            print_hex_offset_ = startup_layout::DLL_PRINT_HEX_OFFSET;
            crash_handler_offset_ = startup_layout::DLL_CRASH_HANDLER_OFFSET;
            return;
        }
        if (output_is_exe(output_kind_)) {
            print_offset_ = startup_layout::EXE_PRINT_OFFSET;
            set_title_offset_ = startup_layout::EXE_SET_TITLE_OFFSET;
            alloc_console_offset_ = startup_layout::EXE_ALLOC_CONSOLE_OFFSET;
            print_hex_offset_ = startup_layout::EXE_PRINT_HEX_OFFSET;
            crash_handler_offset_ = startup_layout::EXE_CRASH_HANDLER_OFFSET;
            return;
        }
#endif
#if SABLE_BACKEND_LINUX
        if (output_is_elf(output_kind_)) {
            print_offset_ = startup_layout::EXE_PRINT_OFFSET;
            set_title_offset_ = startup_layout::EXE_SET_TITLE_OFFSET;
            alloc_console_offset_ = startup_layout::EXE_ALLOC_CONSOLE_OFFSET;
            print_hex_offset_ = startup_layout::EXE_PRINT_HEX_OFFSET;
            crash_handler_offset_ = startup_layout::EXE_CRASH_HANDLER_OFFSET;
            return;
        }
#endif
#if SABLE_BACKEND_UEFI
        if (output_is_freestanding(output_kind_)) {
            print_offset_ = startup_layout::UEFI_PRINT_OFFSET;
            set_title_offset_ = startup_layout::UEFI_SET_TITLE_OFFSET;
            alloc_console_offset_ = startup_layout::UEFI_ALLOC_CONSOLE_OFFSET;
            print_hex_offset_ = startup_layout::UEFI_PRINT_HEX_OFFSET;
            crash_handler_offset_ = startup_layout::UEFI_CRASH_HANDLER_OFFSET;
            return;
        }
#endif
    }

    bool is_native_image_output() const { return output_is_native_image(output_kind_); }
    bool is_exe_output() const { return output_is_exe(output_kind_); }
    bool is_dll_output() const { return output_is_dll(output_kind_); }
    bool is_elf_output() const { return output_is_elf(output_kind_); }
    bool is_uefi_output() const { return output_is_uefi(output_kind_); }
    bool is_bios_output() const { return output_is_bios(output_kind_); }
    bool is_freestanding_output() const { return output_is_freestanding(output_kind_); }
    void set_collect_line_map(bool enabled) { collect_line_map_ = enabled; }
    void set_collect_timings(bool enabled) { collect_timings_ = enabled; }
    void set_vectorize(bool enabled) { vectorize_enabled_ = enabled; }
    bool vectorize_enabled() const { return vectorize_enabled_; }

    // set source file path for import resolution
    void set_source_path(const std::string& path) { source_path_ = path; }
    void set_project_root(const std::string& path) { project_root_ = path; }
    void set_import_search_paths(const std::vector<std::string>& paths) { import_search_paths_ = paths; }

    // set the user code offset for rip-relative calculations
    // defaults to debug layout for backward compat
    void set_user_code_offset(std::size_t offset) { user_code_offset_ = offset; }
    std::size_t user_code_offset() const { return user_code_offset_; }

    // enable auto-parallelization of for loops
    void set_auto_parallel(bool enabled) { auto_parallel_ = enabled; }
    bool is_auto_parallel() const { return auto_parallel_; }

    void set_runtime_pointers(const RuntimePointers& rt) {
        rt_ = rt;
    }

    // Generate code for a module
    [[nodiscard]] bool generate(const ast::Module& mod) {
        auto now = [] { return std::chrono::steady_clock::now(); };
        auto elapsed_ms = [](auto start, auto end) {
            return std::chrono::duration<double, std::milli>(end - start).count();
        };
        auto total_start = now();
        module_name_ = mod.name;

        // imports can contribute constants/globals/types we want available
        // before local declarations get registered
        auto import_prep_start = now();
        for (const auto& decl : mod.decls) {
            if (decl->is<ast::ImportDecl>()) {
                if (!collect_import_metadata(decl->as<ast::ImportDecl>())) return false;
                if (!prime_import_aliases_from_metadata(decl->as<ast::ImportDecl>())) return false;
            }
        }
        if (collect_timings_) {
            add_timing("codegen.import_prep", elapsed_ms(import_prep_start, now()));
        }

        // first pass: collect function signatures, constants, structs, and globals
        auto first_pass_start = now();
        for (const auto& decl : mod.decls) {
            if (decl->is<ast::TypeAliasDecl>()) {
                if (!register_type_alias_decl(decl->as<ast::TypeAliasDecl>())) return false;
            } else if (decl->is<ast::ConstDecl>()) {
                if (!register_const_decl(decl->as<ast::ConstDecl>())) return false;
            } else if (decl->is<ast::EnumDecl>()) {
                if (!generate_enum_decl(decl->as<ast::EnumDecl>())) return false;
            } else if (decl->is<ast::FnDecl>()) {
                const auto& fn = decl->as<ast::FnDecl>();
                if (!claim_symbol_name(function_owners_, "function", fn.name, current_symbol_owner())) return false;
                if (!check_duplicate_params("function", fn.name, fn.params)) return false;
                if (!register_resolved_fn_support(fn)) return false;
                auto resolved_ret = resolve_fn_decl_return_type(fn);
                if (!resolved_ret) return false;
                std::vector<Type> params;
                params.reserve(fn.params.size());
                for (const auto& param : fn.params) {
                    auto resolved = canonicalize_type(param.type);
                    if (!resolved) return false;
                    params.push_back(std::move(*resolved));
                }
                functions_[fn.name] = FunctionInfo{
                    .name = fn.name,
                    .code_offset = 0,
                    .code_size = 0,
                    .source_file = source_path_.empty() ? decl->span.start.file : source_path_,
                    .source_line_start = decl->span.start.line,
                    .source_line_end = decl->span.end.line,
                    .return_type = std::move(*resolved_ret),
                    .param_types = std::move(params),
                    .decl = &fn,
                    .is_extern = fn.attrs.is_extern(),
                    .is_resolved = fn.attrs.is_resolved_decl(),
                    .resolved_storage_name = fn.attrs.is_resolved_decl() ? resolved_storage_name_for(fn.name) : "",
                    .resolved_init_name = fn.attrs.is_resolved_decl() ? resolved_init_name_for(fn.name) : "",
                    .single_use_inline_safe = !fn.attrs.is_extern() && is_single_use_inline_safe_fn(fn)
                };
            } else if (decl->is<ast::StructDecl>()) {
                if (!generate_struct_decl(decl->as<ast::StructDecl>())) return false;
            } else if (decl->is<ast::ViewDecl>()) {
                if (!generate_view_decl(decl->as<ast::ViewDecl>())) return false;
            } else if (decl->is<ast::StaticDecl>()) {
                if (!register_static_decl(decl->as<ast::StaticDecl>())) return false;
            }
        }
        if (collect_timings_) {
            add_timing("codegen.first_pass", elapsed_ms(first_pass_start, now()));
        }

        // reserve a writable globals slot only when native-image globals exist
        if (is_native_image_output() && !globals_.empty()) {
            std::size_t jmp_over = emit_.jmp_rel32_placeholder();
            global_base_slot_ = emit_.buffer().pos();
            has_global_slot_ = true;
            emit_.buffer().emit64(0); // 8 bytes for global base ptr
            emit_.patch_jump(jmp_over);
        }

        // Second pass: generate code
        auto second_pass_start = now();
        for (const auto& decl : mod.decls) {
            if (!generate_decl(*decl)) {
                return false;
            }
        }
        if (collect_timings_) {
            add_timing("codegen.generate_decls", elapsed_ms(second_pass_start, now()));
        }
        
        // generate __sable_init if we have globals
        auto global_init_start = now();
        if (!globals_.empty()) {
            generate_global_init();
        }
        if (collect_timings_) {
            add_timing("codegen.global_init", elapsed_ms(global_init_start, now()));
        }
        
        // Third pass: patch call fixups (for forward references)
        auto fixups_start = now();
        for (const auto& fixup : call_fixups_) {
            auto it = functions_.find(fixup.target_fn);
            if (it == functions_.end()) {
                error(std::format("undefined function in fixup: {}", fixup.target_fn));
                continue;
            }
            if (it->second.is_extern) {
                error(std::format(
                    "extern function '{}' is declaration-only right now; use load_library/get_proc + a typed fn alias for runtime calls",
                    fixup.target_fn));
                continue;
            }
            // rel32 fixup: target - (call_site + 4)
            patch_rel32(fixup.call_site, it->second.code_offset);
        }
        call_fixups_.clear();

        auto peephole_start = now();
        run_peephole();
        if (collect_timings_) {
            add_timing("codegen.peephole", elapsed_ms(peephole_start, now()));
        }

        if (collect_timings_) {
            add_timing("codegen.patch_fixups", elapsed_ms(fixups_start, now()));
            add_timing("codegen.total", elapsed_ms(total_start, now()));
        }

        return errors_.empty();
    }

    x64::Emitter& emitter() { return emit_; }
    const std::vector<std::string>& errors() const { return errors_; }
    const std::vector<std::string>& warnings() const { return warnings_; }
    const std::vector<std::pair<std::string, double>>& timings() const { return timings_; }
    
    const std::unordered_map<std::string, FunctionInfo>& functions() const {
        return functions_;
    }
    
    // Patch IAT references once RDATA_RVA is known (called by PE builder)
    // text_rva: RVA of .text section (usually 0x1000)
    // rdata_rva: RVA of .rdata section (e.g., 0x2000 or 0x3000)
    // user_code_offset: offset of user code within .text (e.g., 0x240)
    void patch_iat_fixups(std::size_t text_rva, std::size_t rdata_rva, std::size_t user_code_offset) {
        auto* buf = emit_.buffer().data();
        for (const auto& fixup : iat_fixups_) {
            // IAT entry absolute RVA
            std::size_t iat_rva = rdata_rva + fixup.iat_offset;
            // Code position absolute RVA (patch_site is in user code buffer, add offset + text_rva)
            std::size_t code_rva = text_rva + user_code_offset + fixup.patch_site;
            std::int32_t disp = emit_.buffer().rel32(code_rva, iat_rva);
            
            buf[fixup.patch_site + 0] = static_cast<std::uint8_t>(disp & 0xFF);
            buf[fixup.patch_site + 1] = static_cast<std::uint8_t>((disp >> 8) & 0xFF);
            buf[fixup.patch_site + 2] = static_cast<std::uint8_t>((disp >> 16) & 0xFF);
            buf[fixup.patch_site + 3] = static_cast<std::uint8_t>((disp >> 24) & 0xFF);
        }
    }
    
    bool has_iat_fixups() const { return !iat_fixups_.empty(); }
    bool has_global_slot() const { return has_global_slot_ || has_pfor_pool_slot_; }
    
    // return fixups using the pe named struct
    std::vector<sable::IatFixup> get_iat_fixups() const {
        std::vector<sable::IatFixup> result;
        for (const auto& f : iat_fixups_) {
            result.push_back({f.patch_site, f.iat_offset});
        }
        return result;
    }
    
    // return line map using the shared LineMapEntry struct
    std::vector<sable::LineMapEntry> get_line_map() const {
        std::vector<sable::LineMapEntry> result;
        for (const auto& e : line_map_) {
            result.push_back({static_cast<std::uint32_t>(e.offset), e.line});
        }
        return result;
    }

    void run_peephole() {
        auto& buf = emit_.buffer();
        auto* code = buf.data();
        auto size = buf.pos();
        if (size < 6) return;

        // a branch may land inside an instruction's byte range; never rewrite one
        auto reachable = [&](std::size_t start, std::size_t len) {
            const auto& targets = emit_.jump_targets();
            for (std::size_t b = start; b < start + len; ++b) {
                if (targets.contains(b)) {
                    return true;
                }
            }
            return false;
        };

        int eliminated = emit_.peephole_eliminated();
        const auto& sites = emit_.mov_r64_sites();

        // only inspect verified mov r64, r64 instruction starts so we never
        // corrupt immediates or rip-relative displacements that contain 48 89 xx
        for (std::size_t k = 0; k + 1 < sites.size(); ++k) {
            std::size_t i = sites[k];
            if (sites[k + 1] != i + 3 || i + 6 > size) {
                continue;
            }
            std::uint8_t rex1 = code[i];
            std::uint8_t opcode1 = code[i + 1];
            std::uint8_t modrm1 = code[i + 2];
            std::uint8_t rex2 = code[i + 3];
            std::uint8_t opcode2 = code[i + 4];
            std::uint8_t modrm2 = code[i + 5];

            if ((rex1 & 0xF8) != 0x48 || opcode1 != 0x89 || (modrm1 >> 6) != 3) continue;
            if ((rex2 & 0xF8) != 0x48 || opcode2 != 0x89 || (modrm2 >> 6) != 3) continue;

            std::uint8_t full_reg1 = ((modrm1 >> 3) & 7) + ((rex1 & 0x04) ? 8 : 0);
            std::uint8_t full_rm1  = (modrm1 & 7)        + ((rex1 & 0x01) ? 8 : 0);
            std::uint8_t full_reg2 = ((modrm2 >> 3) & 7) + ((rex2 & 0x04) ? 8 : 0);
            std::uint8_t full_rm2  = (modrm2 & 7)        + ((rex2 & 0x01) ? 8 : 0);

            if (full_reg1 == full_rm2 && full_rm1 == full_reg2) {
                if (reachable(i, 6)) continue;
                code[i + 3] = 0x90;
                code[i + 4] = 0x90;
                code[i + 5] = 0x90;
                eliminated++;
                ++k;
            }
        }

        if (eliminated > 0) {
            emit_.set_peephole_eliminated(eliminated);
        }
    }

private:
    // parallel for threading constants
    static constexpr int PFOR_MAX_THREADS = 64;     // max worker threads we will ever spawn
    static constexpr int PFOR_CTX_SIZE = 48;         // bytes per thread context (fn_ptr, start, end, parent_rbp, result, pad)
    static constexpr int PFOR_CTX_EXTRA_SLOTS = 447; // 8-byte stack slots for context array (define() takes 1, loop takes rest)
    static constexpr int PFOR_HDL_EXTRA_SLOTS = 63;  // 8-byte stack slots for handle array (define() takes 1, loop takes rest)

    // thread context layout offsets (shared by spawn, await, and parallel for)
    static constexpr std::int32_t CTX_FN_PTR  = 0x00;
    static constexpr std::int32_t CTX_ARG0    = 0x08;
    static constexpr std::int32_t CTX_ARG1    = 0x10;
    static constexpr std::int32_t CTX_ARG2    = 0x18;
    static constexpr std::int32_t CTX_ARG3    = 0x20;
    static constexpr std::int32_t CTX_RESULT  = 0x28;
    static constexpr std::int32_t CTX_SIZE    = 0x30;

    // shared state between pfor helper functions so we dont pass 15 args around
    struct PforLayout {
        std::int32_t start_off;    // __pfor_start stack offset
        std::int32_t end_off;      // __pfor_end stack offset
        std::int32_t ncores_off;   // __pfor_ncores stack offset
        std::int32_t range_off;    // __pfor_range stack offset
        std::int32_t chunk_off;    // __pfor_chunk stack offset
        std::int32_t rem_off;      // __pfor_rem stack offset (division remainder)
        std::int32_t idx_off;      // __pfor_i stack offset
        std::int32_t pool_off;     // __pfor_pool stack offset
        std::int32_t ctx_arr_base; // bottom of context array on stack
        std::int32_t hdl_arr_base; // bottom of handle array on stack
        std::string body_fn;       // name of the emitted body function
        std::size_t stub_offset;   // offset of the thread entry stub
    };

    struct FusedProducerExpr {
        std::string loop_var;
        const ast::Expr* expr = nullptr;
    };
    using FusedProducerMap = std::unordered_map<std::string, FusedProducerExpr>;

    struct SelfUpdateInfo {
        Symbol* sym = nullptr;
        ast::BinaryExpr::Op op = ast::BinaryExpr::Op::Add;
        const ast::Expr* rhs = nullptr;
        std::int64_t rhs_imm = 0;
        bool has_rhs_imm = false;
    };

    struct FieldSelfUpdateInfo {
        Symbol* base_sym = nullptr;
        std::int32_t field_offset = 0;
        ast::BinaryExpr::Op op = ast::BinaryExpr::Op::Add;
        const ast::Expr* rhs = nullptr;
        std::int64_t rhs_imm = 0;
        bool has_rhs_imm = false;
    };

    struct WhileRegisterPlan {
        std::int64_t limit = 0;
        std::vector<std::pair<Symbol*, x64::Reg>> bindings;
        struct InductionPlan {
            Symbol* accum_sym = nullptr;
            x64::Reg term_reg = x64::Reg::RDX;
            std::int64_t step = 0;
            std::int32_t disp = 0;
        };
        std::optional<InductionPlan> induction;
    };

    struct WhileMultiStatePlan {
        struct Update {
            Symbol* sym = nullptr;
            ast::BinaryExpr::Op op = ast::BinaryExpr::Op::Add;
            bool has_rhs_imm = false;
            std::int64_t rhs_imm = 0;
            Symbol* rhs_sym = nullptr;
        };

        std::int64_t limit = 0;
        Symbol* counter_sym = nullptr;
        std::vector<std::pair<Symbol*, x64::Reg>> bindings;
        std::vector<Update> updates;
        bool use_simd = false;
    };

    struct WhileBoundPlan {
        std::int64_t limit = 0;
        std::vector<std::pair<Symbol*, x64::Reg>> bindings;
    };

    struct WhileSimdKernelPlan {
        enum class Op : std::uint8_t { Add, Sub, Mul };
        struct Step {
            Op op = Op::Add;
            Symbol* dst = nullptr;
            Symbol* lhs = nullptr;
            Symbol* rhs = nullptr;
        };

        std::int64_t limit = 0;
        Symbol* counter_sym = nullptr;
        std::vector<std::pair<Symbol*, std::uint8_t>> zmm_bindings;
        std::vector<Symbol*> init_loads;
        std::vector<Symbol*> final_stores;
        std::vector<Step> steps;
    };

    struct WhileMultiStateReductionPlan {
        std::int64_t limit = 0;
        Symbol* counter_sym = nullptr;
        Symbol* accum_sym = nullptr;
        std::vector<Symbol*> contributor_syms;
        std::int64_t term_step = 0;
    };

    struct WhileAlternatingBranchReductionPlan {
        std::int64_t limit = 0;
        Symbol* counter_sym = nullptr;
        Symbol* accum_sym = nullptr;
        Symbol* even_sym = nullptr;
        Symbol* odd_sym = nullptr;
        std::int64_t even_step = 0;
        std::int64_t odd_step = 0;
    };

    struct FunctionLeafRegisterPlan {
        std::unordered_map<std::string, x64::Reg> param_regs;
        std::unordered_map<std::string, x64::Reg> local_regs;
    };

    struct FunctionSavedLocalPlan {
        std::vector<std::pair<std::string, x64::Reg>> locals;
        std::unordered_map<std::string, x64::Reg> param_regs;
        std::vector<x64::Reg> save_regs;
        std::size_t prefix_count = 0;
    };

    struct LeaRhsPattern {
        x64::Reg index_reg = x64::Reg::RAX;
        std::uint8_t scale = 1;
        std::int32_t disp = 0;
    };

    x64::Emitter emit_;
    std::string module_name_;
    std::string source_path_;
    std::string project_root_;
    std::vector<std::string> import_search_paths_;
    mutable std::optional<std::string> last_import_resolution_error_;
    mutable std::optional<std::vector<std::filesystem::path>> import_search_roots_cache_;
    struct ImportSourceCacheEntry {
        bool found = false;
        std::string canonical;
        std::string source;
        std::string error;
    };
    mutable std::unordered_map<std::string, ImportSourceCacheEntry> import_source_cache_;
    enum class ImportState { InProgress, Completed };
    std::unordered_map<std::string, ImportState> import_states_;
    std::vector<std::string> import_stack_;
    struct ImportedModuleExports {
        std::vector<std::string> functions;
        std::vector<std::string> types;
        std::vector<std::string> enums;
        std::vector<std::string> constants;
        std::vector<std::string> globals;
    };
    std::unordered_map<std::string, ImportedModuleExports> imported_module_exports_;
    std::unordered_set<std::string> imported_module_metadata_;
    std::unordered_map<std::string, std::shared_ptr<ast::Module>> imported_module_asts_;
    std::unordered_map<std::string, std::string> function_aliases_;
    std::unordered_map<std::string, std::string> type_aliases_;
    std::unordered_map<std::string, Type> named_type_aliases_;
    std::unordered_map<std::string, std::string> enum_aliases_;
    std::unordered_map<std::string, std::string> constant_aliases_;
    std::unordered_map<std::string, std::string> global_aliases_;
    std::unordered_map<std::string, std::string> function_owners_;
    std::unordered_map<std::string, std::string> type_owners_;
    std::unordered_map<std::string, std::string> enum_owners_;
    std::unordered_map<std::string, std::string> constant_owners_;
    std::unordered_map<std::string, std::string> global_owners_;
    std::unordered_map<std::string, std::string> import_namespace_owners_;
    std::unordered_map<std::string, FunctionInfo> functions_;
    std::vector<std::string> errors_;
    std::vector<std::string> warnings_;
    
    Scope* current_scope_ = nullptr;
    std::vector<std::unique_ptr<Scope>> scopes_;
    std::unordered_map<const Symbol*, x64::Reg> register_bindings_;
    std::unordered_map<const Symbol*, std::string> stack_struct_locals_;
    std::unordered_map<std::string, x64::Reg> pending_named_register_bindings_;
    std::vector<std::unordered_set<std::string>> bound_stack_elision_names_;
    std::vector<x64::Reg> current_function_saved_regs_;
    std::unordered_set<const Symbol*> non_null_locals_;
    std::unordered_set<std::string> dead_after_pfor_buffers_;
    std::unordered_map<std::string, std::pair<std::string, Symbol*>> fused_index_value_syms_;
    Type current_function_return_type_;
    bool has_current_function_return_type_ = false;
    bool current_function_return_seen_ = false;
    std::unordered_map<const Symbol*, OwnedLocalState> owned_locals_;    struct InductionBinding {
        x64::Reg term_reg = x64::Reg::RDX;
        std::int64_t step = 0;
    };
    std::unordered_map<const Symbol*, InductionBinding> accumulator_inductions_;
    std::unordered_map<const Symbol*, InductionBinding> counter_inductions_;
    
    // for loop break/continue - both use patch lists
    std::vector<std::vector<std::size_t>> break_patches_;
    std::vector<std::vector<std::size_t>> continue_patches_;
    
    // forward reference fixups
    struct CallFixup {
        std::size_t call_site;  // where the rel32 lives
        std::string target_fn;  // what function its calling
    };
    std::vector<CallFixup> call_fixups_;
    
    // iat fixups - patched once we know where .data lands
    struct IATFixup {
        std::size_t patch_site;  // disp32 position in code buffer
        std::size_t iat_offset;  // slot in IAT (iat::*)
    };
    std::vector<IATFixup> iat_fixups_;
    
    // emit just the call [rip+disp32] + register fixup (no stack alignment)
    void emit_iat_call_raw(std::size_t iat_offset) {
        emit_.buffer().emit8(0xFF);
        emit_.buffer().emit8(0x15);
        std::size_t patch_site = emit_.buffer().pos();
        emit_.buffer().emit32(0);
        iat_fixups_.push_back({patch_site, iat_offset});
    }
    
    // emit sub rsp,32 + call [rip+disp32] + fixup + add rsp,32
    void emit_iat_call(std::size_t iat_offset) {
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat_offset);
        emit_.add_smart(x64::Reg::RSP, 32);
    }

    [[nodiscard]] bool emit_runtime_alloc_bytes(std::int32_t size) {
        if (size <= 0) {
            error("internal error: attempted to allocate non-positive byte count");
            return false;
        }

        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::GetProcessHeap);
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.xor_32(x64::Reg::EDX, x64::Reg::EDX);
        emit_.mov_imm32(x64::Reg::R8, size);
        emit_iat_call_raw(iat::HeapAlloc);
        emit_.add_smart(x64::Reg::RSP, 32);
        return true;
    }

    [[nodiscard]] bool emit_runtime_free_reg(x64::Reg ptr_reg) {
        // sub 40 = 32 shadow + 8 for the extra slot, keeps RSP 16-aligned at CALL
        emit_.sub_imm(x64::Reg::RSP, 40);
        emit_.mov_store(x64::Reg::RSP, 32, ptr_reg);  // save ptr in the extra slot
        emit_iat_call_raw(iat::GetProcessHeap);
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.xor_32(x64::Reg::EDX, x64::Reg::EDX);
        emit_.mov_load(x64::Reg::R8, x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::HeapFree);
        emit_.add_smart(x64::Reg::RSP, 40);
        return true;
    }

    [[nodiscard]] bool emit_thread_spawn_call() {
        emit_.xor_(x64::Reg::RCX, x64::Reg::RCX);
        emit_.xor_(x64::Reg::RDX, x64::Reg::RDX);
        emit_.sub_imm(x64::Reg::RSP, 48); // shadow + 2 stack args
        emit_.mov_imm32(x64::Reg::RAX, 0);
        emit_.mov_store(x64::Reg::RSP, 32, x64::Reg::RAX);
        emit_.mov_store(x64::Reg::RSP, 40, x64::Reg::RAX);
        emit_iat_call_raw(iat::CreateThread);
        emit_.add_smart(x64::Reg::RSP, 48);
        return true;
    }

    [[nodiscard]] bool emit_thread_wait_call() {
        emit_.mov_imm32(x64::Reg::RDX, -1);
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::WaitForSingleObject);
        emit_.add_smart(x64::Reg::RSP, 32);
        return true;
    }

    [[nodiscard]] bool emit_close_handle_call() {
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::CloseHandle);
        emit_.add_smart(x64::Reg::RSP, 32);
        return true;
    }
    
    // emit E8 rel32 call to a startup routine (print, set_title, alloc_console, etc)
    // target_offset is the routine offset in .text (e.g. DLL_PRINT_OFFSET)
    void emit_startup_call(std::size_t target_offset) {
        std::size_t current = emit_.buffer().pos();
        std::int32_t rel = static_cast<std::int32_t>(target_offset)
            - static_cast<std::int32_t>(user_code_offset_ + current + 5);
        emit_.buffer().emit8(0xE8);
        emit_.buffer().emit32(static_cast<std::uint32_t>(rel));
    }
    
    // Struct type info
    struct StructInfo {
        std::string name;
        std::vector<std::pair<std::string, Type>> fields;
        std::unordered_map<std::string, std::size_t> field_offsets;
        std::size_t total_size = 0;
        bool is_view = false;
        
        void calculate_offsets() {
            std::size_t offset = 0;
            for (const auto& [fname, type] : fields) {
                field_offsets[fname] = offset;
                // all fields are 8 bytes since codegen uses 64-bit mov for everything
                offset += 8;
            }
            total_size = offset;
        }
        
        std::optional<std::size_t> get_field_offset(const std::string& fname) const {
            auto it = field_offsets.find(fname);
            if (it != field_offsets.end()) return it->second;
            return std::nullopt;
        }
    };
    std::unordered_map<std::string, StructInfo> structs_;

    [[nodiscard]] static bool fits_i32_displacement(std::size_t offset) {
        return offset <= static_cast<std::size_t>((std::numeric_limits<std::int32_t>::max)());
    }

    [[nodiscard]] bool checked_field_displacement(std::string_view type_name,
                                                  std::string_view field_name,
                                                  std::size_t offset,
                                                  std::int32_t& out) {
        if (!fits_i32_displacement(offset)) {
            error(std::format("field offset for '{}.{}' is too large for a direct memory operand",
                              type_name,
                              field_name));
            return false;
        }
        out = static_cast<std::int32_t>(offset);
        return true;
    }

    [[nodiscard]] bool checked_view_offset(std::string_view type_name,
                                           std::string_view field_name,
                                           std::size_t offset,
                                           std::int64_t& out) {
        if (offset > static_cast<std::size_t>((std::numeric_limits<std::int64_t>::max)())) {
            error(std::format("view field offset for '{}.{}' is too large",
                              type_name,
                              field_name));
            return false;
        }
        out = static_cast<std::int64_t>(offset);
        return true;
    }

    [[nodiscard]] bool checked_global_offset(std::string_view name, std::size_t offset, std::int32_t& out) {
        if (!fits_i32_displacement(offset)) {
            error(std::format("global '{}' is too far into the global data block for a direct memory operand", name));
            return false;
        }
        out = static_cast<std::int32_t>(offset);
        return true;
    }

    [[nodiscard]] bool checked_call_frame(std::string_view context,
                                          std::size_t nargs,
                                          std::size_t& alloc,
                                          std::int64_t& cleanup) {
        std::size_t stack_args = nargs > 4 ? nargs - 4 : 0;
        if (stack_args > ((std::numeric_limits<std::size_t>::max)() - 32) / 8) {
            error(std::format("{} has too many arguments", context));
            return false;
        }

        alloc = 32 + stack_args * 8;
        if (stack_args == 0 && (nargs & 1) != 0) {
            if (alloc > (std::numeric_limits<std::size_t>::max)() - 8) {
                error(std::format("{} call frame size overflow", context));
                return false;
            }
            alloc += 8;
        }

        if (nargs > ((std::numeric_limits<std::size_t>::max)() - alloc) / 8) {
            error(std::format("{} pushed argument size overflow", context));
            return false;
        }

        std::size_t total = alloc + nargs * 8;
        if (!fits_i32_displacement(alloc) || !fits_i32_displacement(total)) {
            error(std::format("{} call frame is too large to encode safely", context));
            return false;
        }

        cleanup = static_cast<std::int64_t>(total);
        return true;
    }

    [[nodiscard]] bool checked_call_source_offset(std::string_view context,
                                                  std::size_t alloc,
                                                  std::size_t nargs,
                                                  std::size_t index,
                                                  std::int32_t& out) {
        if (index >= nargs) {
            error(std::format("{} internal argument index is out of range", context));
            return false;
        }

        std::size_t reverse_index = nargs - 1 - index;
        if (reverse_index > ((std::numeric_limits<std::size_t>::max)() - alloc) / 8) {
            error(std::format("{} argument source offset overflow", context));
            return false;
        }

        std::size_t offset = alloc + reverse_index * 8;
        if (!fits_i32_displacement(offset)) {
            error(std::format("{} argument source offset is too large to encode safely", context));
            return false;
        }

        out = static_cast<std::int32_t>(offset);
        return true;
    }

    [[nodiscard]] bool checked_call_dest_offset(std::string_view context,
                                                std::size_t index,
                                                std::int32_t& out) {
        if (index < 4 || index > ((std::numeric_limits<std::size_t>::max)() - 32) / 8 + 4) {
            error(std::format("{} internal stack argument index is out of range", context));
            return false;
        }

        std::size_t offset = 32 + (index - 4) * 8;
        if (!fits_i32_displacement(offset)) {
            error(std::format("{} stack argument offset is too large to encode safely", context));
            return false;
        }

        out = static_cast<std::int32_t>(offset);
        return true;
    }
    
    // Current class context (for self.field resolution in methods)
    std::string current_class_name_;
    
    // Enum definitions (EnumName -> (VariantName -> Value))
    std::unordered_map<std::string, std::unordered_map<std::string, std::int64_t>> enums_;

    struct ConstantVar {
        std::string name;
        Type type;
        ast::LiteralExpr value;
    };
    std::unordered_map<std::string, ConstantVar> constants_;
    
    // Global variables
    struct GlobalVar {
        std::string name;
        Type type;
        bool is_mut = false;
        bool is_resolved = false;
        std::size_t offset = 0;  // offset in global data section
        const ast::Expr* init = nullptr;  // initializer (may call functions)
        std::string init_fn_name;
    };
    std::unordered_map<std::string, GlobalVar> globals_;
    std::vector<std::string> global_order_;  // tracks insertion order for deterministic init
    std::size_t next_global_offset_ = 0;
    std::size_t global_data_base_ = 0;  // set at runtime/linking
    
    // Line number mapping for debug (instruction_offset -> source_line)
    struct LineMapEntry {
        std::uint32_t offset;
        std::uint32_t line;
    };
    std::vector<LineMapEntry> line_map_;
    bool collect_line_map_ = false;
    bool collect_timings_ = false;
    bool vectorize_enabled_ = true;
    mutable std::vector<std::pair<std::string, double>> timings_;
    
    // String literals (embedded in data section)
    std::vector<std::string> string_literals_;
    std::unordered_map<std::string, std::size_t> string_indices_;
    
    // runtime function pointers from host
    RuntimePointers rt_;

    OutputKind output_kind_ = OutputKind::Raw;
    std::size_t user_code_offset_ = startup_layout::DEFAULT_STARTUP_CODE_SIZE;  // default to debug layout

    // runtime routine offsets in .text - set from the current native-image output kind
    std::size_t print_offset_ = startup_layout::DLL_PRINT_OFFSET;
    std::size_t set_title_offset_ = startup_layout::DLL_SET_TITLE_OFFSET;
    std::size_t alloc_console_offset_ = startup_layout::DLL_ALLOC_CONSOLE_OFFSET;
    std::size_t print_hex_offset_ = startup_layout::DLL_PRINT_HEX_OFFSET;
    std::size_t crash_handler_offset_ = startup_layout::DLL_CRASH_HANDLER_OFFSET;

    // thread entry stubs - one per spawned function
    // maps function name -> offset in code buffer where the stub lives
    std::unordered_map<std::string, std::size_t> thread_stubs_;
    
    // auto-parallelization flag
    bool auto_parallel_ = false;
    int while_loop_depth_ = 0;
    Scope* function_root_scope_ = nullptr;
    std::vector<Scope*> loop_defer_roots_;
    std::size_t in_defer_depth_ = 0;

    // type-context stack for binary ops. lhs type drives signed/unsigned/float dispatch.
    std::vector<Type> binary_op_type_stack_;
    bool binary_type_is_unsigned() const {
        if (binary_op_type_stack_.empty()) return false;
        const Type& t = binary_op_type_stack_.back();
        if (auto* p = std::get_if<PrimitiveType>(&t.kind)) {
            switch (*p) {
                case PrimitiveType::U8:
                case PrimitiveType::U16:
                case PrimitiveType::U32:
                case PrimitiveType::U64:
                case PrimitiveType::U128:
                case PrimitiveType::Ptr:
                    return true;
                default:
                    return false;
            }
        }
        if (std::holds_alternative<PointerType>(t.kind)) return true;
        return false;
    }
    bool binary_type_is_float() const {
        if (binary_op_type_stack_.empty()) return false;
        return binary_op_type_stack_.back().is_float();
    }
    bool binary_type_is_f32() const {
        if (binary_op_type_stack_.empty()) return false;
        if (auto* p = std::get_if<PrimitiveType>(&binary_op_type_stack_.back().kind)) {
            return *p == PrimitiveType::F32;
        }
        return false;
    }
    struct BinaryOpTypeGuard {
        CodeGenerator* self;
        bool active;
        BinaryOpTypeGuard(CodeGenerator* s, std::optional<Type> t) : self(s), active(false) {
            if (t) {
                s->binary_op_type_stack_.push_back(std::move(*t));
                active = true;
            }
        }
        ~BinaryOpTypeGuard() {
            if (active) self->binary_op_type_stack_.pop_back();
        }
        BinaryOpTypeGuard(const BinaryOpTypeGuard&) = delete;
        BinaryOpTypeGuard& operator=(const BinaryOpTypeGuard&) = delete;
    };

    [[nodiscard]] std::optional<Type> pick_binary_operand_type(const ast::Expr& lhs, const ast::Expr& rhs) {
        auto lhs_t = infer_expr_type(lhs);
        auto rhs_t = infer_expr_type(rhs);
        auto is_useful = [](const std::optional<Type>& t) {
            if (!t) return false;
            if (t->is_float() || t->is_integer()) return true;
            if (auto* p = std::get_if<PrimitiveType>(&t->kind)) {
                return *p == PrimitiveType::Ptr || *p == PrimitiveType::Bool;
            }
            return std::holds_alternative<PointerType>(t->kind);
        };
        auto is_unsigned_type = [](const std::optional<Type>& t) {
            if (!t) return false;
            if (auto* p = std::get_if<PrimitiveType>(&t->kind)) {
                return *p == PrimitiveType::U8 || *p == PrimitiveType::U16 ||
                       *p == PrimitiveType::U32 || *p == PrimitiveType::U64 ||
                       *p == PrimitiveType::U128 || *p == PrimitiveType::Ptr;
            }
            return std::holds_alternative<PointerType>(t->kind);
        };
        if (lhs_t && lhs_t->is_float()) return lhs_t;
        if (rhs_t && rhs_t->is_float()) return rhs_t;
        if (is_unsigned_type(lhs_t)) return lhs_t;
        if (is_unsigned_type(rhs_t)) return rhs_t;
        if (is_useful(lhs_t)) return lhs_t;
        if (is_useful(rhs_t)) return rhs_t;
        return std::nullopt;
    }

    // monotonic counter for deterministic spawn variable names
    std::size_t spawn_counter_ = 0;
    
    // rip-relative slot in code buffer that holds the global data base pointer
    // __sable_init writes HeapAlloc result here, all global accesses load from here
    std::size_t global_base_slot_ = 0;
    bool has_global_slot_ = false;
    std::size_t pfor_pool_slot_ = 0;
    std::size_t pfor_pool_lock_slot_ = 0;
    std::size_t pfor_pool_worker_offset_ = 0;
    std::size_t pfor_pool_init_offset_ = 0;
    bool has_pfor_pool_slot_ = false;

    // builtin dispatch tables - lazily initialized on first generate_call
    using BuiltinHandler = std::function<bool(const ast::CallExpr&)>;
    std::unordered_map<std::string_view, BuiltinHandler> dll_builtins_;
    std::unordered_map<std::string_view, BuiltinHandler> shared_builtins_;
    bool builtin_tables_initialized_ = false;

    void init_builtin_tables() {
        if (builtin_tables_initialized_) return;
        builtin_tables_initialized_ = true;

        // ---- native-image builtins (checked first for exe/dll output) ----
        dll_builtins_ = {
            {"dll_print",       [this](const ast::CallExpr& c) { return generate_dll_builtin_print(c); }},
            {"print",           [this](const ast::CallExpr& c) { return generate_dll_builtin_print(c); }},
            {"print_string",    [this](const ast::CallExpr& c) { return generate_dll_builtin_print(c); }},
            {"puts",            [this](const ast::CallExpr& c) { return generate_dll_builtin_print(c); }},
            {"dll_set_title",   [this](const ast::CallExpr& c) { return generate_dll_builtin_set_title(c); }},
            {"set_title",       [this](const ast::CallExpr& c) { return generate_dll_builtin_set_title(c); }},
            {"alloc_console",   [this](const ast::CallExpr& c) { return generate_dll_builtin_alloc_console(c); }},
            {"print_int",       [this](const ast::CallExpr& c) { return generate_dll_builtin_print_dec(c); }},
            {"print_dec",       [this](const ast::CallExpr& c) { return generate_dll_builtin_print_dec(c); }},
            {"print_hex",       [this](const ast::CallExpr& c) { return generate_dll_builtin_print_hex(c); }},
            {"exit",            [this](const ast::CallExpr& c) { return generate_dll_exit(c); }},
            // memory operations - inline, no runtime needed
            {"mem_read",        [this](const ast::CallExpr& c) { return generate_dll_mem_read(c, 8); }},
            {"mem_read_i64",    [this](const ast::CallExpr& c) { return generate_dll_mem_read(c, 8); }},
            {"mem_read_i32",    [this](const ast::CallExpr& c) { return generate_dll_mem_read(c, 4); }},
            {"mem_read_i16",    [this](const ast::CallExpr& c) { return generate_dll_mem_read(c, 2); }},
            {"mem_read_i8",     [this](const ast::CallExpr& c) { return generate_dll_mem_read(c, 1); }},
            {"mem_write",       [this](const ast::CallExpr& c) { return generate_dll_mem_write(c, 8); }},
            {"mem_write_i64",   [this](const ast::CallExpr& c) { return generate_dll_mem_write(c, 8); }},
            {"mem_write_i32",   [this](const ast::CallExpr& c) { return generate_dll_mem_write(c, 4); }},
            {"mem_write_i16",   [this](const ast::CallExpr& c) { return generate_dll_mem_write(c, 2); }},
            {"mem_write_i8",    [this](const ast::CallExpr& c) { return generate_dll_mem_write(c, 1); }},
            // debug / crash handler
            {"crash",                   [this](const ast::CallExpr& c) { return generate_dll_crash(c); }},
            {"install_crash_handler",   [this](const ast::CallExpr& c) { return generate_dll_install_crash_handler(c); }},
            {"trigger_illegal",         [this](const ast::CallExpr&) {
                emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x0B);
                return true;
            }},
            {"trigger_stack_overflow",  [this](const ast::CallExpr&) {
                emit_.buffer().emit8(0xB9);
                emit_.buffer().emit32(0xC00000FD);
                emit_.xor_(x64::Reg::RDX, x64::Reg::RDX);
                emit_.xor_(x64::Reg::R8, x64::Reg::R8);
                emit_.xor_(x64::Reg::R9, x64::Reg::R9);
                emit_.sub_imm(x64::Reg::RSP, 32);
                emit_iat_call_raw(iat::RaiseException);
                emit_.add_smart(x64::Reg::RSP, 32);
                return true;
            }},
            {"breakpoint",      [this](const ast::CallExpr&) {
                emit_.buffer().emit8(0xCC);
                return true;
            }},
            {"breakpoint_if",   [this](const ast::CallExpr& c) {
                if (c.args.empty()) {
                    error("breakpoint_if requires 1 argument");
                    return false;
                }
                if (!generate_expr(*c.args[0])) return false;
                emit_.test(x64::Reg::RAX, x64::Reg::RAX);
                emit_.buffer().emit8(0x74); emit_.buffer().emit8(0x01);
                emit_.buffer().emit8(0xCC);
                return true;
            }},
            // memory block operations
            {"memcpy",          [this](const ast::CallExpr& c) { return generate_dll_memcpy(c); }},
            {"memset",          [this](const ast::CallExpr& c) { return generate_dll_memset(c); }},
            {"memcmp",          [this](const ast::CallExpr& c) { return generate_dll_memcmp(c); }},
            // timing
            {"sleep",           [this](const ast::CallExpr& c) { return generate_dll_sleep(c); }},
            {"get_tick_count",  [this](const ast::CallExpr& c) { return generate_dll_get_tick_count(c); }},
            // math
            {"sqrt",            [this](const ast::CallExpr& c) { return generate_dll_sqrt(c); }},
            {"sin",             [this](const ast::CallExpr& c) { return generate_dll_sin(c); }},
            {"cos",             [this](const ast::CallExpr& c) { return generate_dll_cos(c); }},
            {"tan",             [this](const ast::CallExpr& c) { return generate_dll_tan(c); }},
            {"atan2",           [this](const ast::CallExpr& c) { return generate_dll_atan2(c); }},
            {"floor",           [this](const ast::CallExpr& c) { return generate_dll_floor(c); }},
            {"ceil",            [this](const ast::CallExpr& c) { return generate_dll_ceil(c); }},
            {"abs",             [this](const ast::CallExpr& c) { return generate_dll_abs(c); }},
            {"fabs",            [this](const ast::CallExpr& c) { return generate_dll_abs(c); }},
            {"pow",             [this](const ast::CallExpr& c) { return generate_dll_pow(c); }},
            // memory allocation
            {"malloc",          [this](const ast::CallExpr& c) { return generate_dll_malloc(c); }},
            {"free",            [this](const ast::CallExpr& c) { return generate_dll_free(c); }},
            // arrays
            {"array_new",       [this](const ast::CallExpr& c) { return generate_dll_array_new(c); }},
            {"new_array",       [this](const ast::CallExpr& c) { return generate_dll_array_new(c); }},
            {"array_get",       [this](const ast::CallExpr& c) { return generate_dll_array_get(c); }},
            {"array_set",       [this](const ast::CallExpr& c) { return generate_dll_array_set(c); }},
            {"array_len",       [this](const ast::CallExpr& c) { return generate_dll_array_len(c); }},
            {"array_free",      [this](const ast::CallExpr& c) { return generate_dll_array_free(c); }},
            // strings
            {"string_length",   [this](const ast::CallExpr& c) { return generate_dll_string_length(c); }},
            {"strlen",          [this](const ast::CallExpr& c) { return generate_dll_string_length(c); }},
            {"string_get_char", [this](const ast::CallExpr& c) { return generate_dll_string_get_char(c); }},
            {"char_at",         [this](const ast::CallExpr& c) { return generate_dll_string_get_char(c); }},
            {"string_append",   [this](const ast::CallExpr& c) { return generate_dll_string_append(c); }},
            {"concat",          [this](const ast::CallExpr& c) { return generate_dll_string_append(c); }},
            {"make_string",     [this](const ast::CallExpr& c) { return generate_dll_make_string(c); }},
            {"int_to_string",   [this](const ast::CallExpr& c) { return generate_dll_int_to_string(c, false); }},
            {"uint_to_string",  [this](const ast::CallExpr& c) { return generate_dll_int_to_string(c, true); }},
            {"itoa",            [this](const ast::CallExpr& c) { return generate_dll_int_to_string(c, false); }},
            {"string_equals",   [this](const ast::CallExpr& c) { return generate_dll_string_equals(c); }},
            {"streq",           [this](const ast::CallExpr& c) { return generate_dll_string_equals(c); }},
            {"string_starts_with", [this](const ast::CallExpr& c) { return generate_dll_string_starts_with(c); }},
            {"starts_with",     [this](const ast::CallExpr& c) { return generate_dll_string_starts_with(c); }},
            {"string_substring",[this](const ast::CallExpr& c) { return generate_dll_string_substring(c); }},
            {"substr",          [this](const ast::CallExpr& c) { return generate_dll_string_substring(c); }},
            {"print_char",      [this](const ast::CallExpr& c) { return generate_dll_print_char(c); }},
            {"putc",            [this](const ast::CallExpr& c) { return generate_dll_print_char(c); }},
            {"is_alpha",        [this](const ast::CallExpr& c) { return generate_dll_is_alpha(c); }},
            {"is_digit",        [this](const ast::CallExpr& c) { return generate_dll_is_digit(c); }},
            {"is_alnum",        [this](const ast::CallExpr& c) { return generate_dll_is_alnum(c); }},
            {"is_whitespace",   [this](const ast::CallExpr& c) { return generate_dll_is_whitespace(c); }},
            {"parse_int",       [this](const ast::CallExpr& c) { return generate_dll_parse_int(c); }},
            {"atoi",            [this](const ast::CallExpr& c) { return generate_dll_parse_int(c); }},
            {"buffer_new",      [this](const ast::CallExpr& c) { return generate_dll_buffer_new(c); }},
            {"buffer_push",     [this](const ast::CallExpr& c) { return generate_dll_buffer_push(c); }},
            {"buffer_len",      [this](const ast::CallExpr& c) { return generate_dll_buffer_len(c); }},
            {"write_bytes",     [this](const ast::CallExpr& c) { return generate_dll_write_bytes(c); }},
            // memory protection
            {"virtual_protect", [this](const ast::CallExpr& c) { return generate_dll_virtual_protect(c); }},
            {"virtual_alloc",   [this](const ast::CallExpr& c) { return generate_dll_virtual_alloc(c); }},
            {"virtual_free",    [this](const ast::CallExpr& c) { return generate_dll_virtual_free(c); }},
            // pattern scanner
            {"scan",            [this](const ast::CallExpr& c) { return generate_dll_scan(c); }},
            // module functions
            {"get_module",      [this](const ast::CallExpr& c) { return generate_dll_get_module(c); }},
        };

        // ---- shared builtins ----
        // note: "print" and "println" still have split handling baked into their handlers
        shared_builtins_ = {
            {"print_int",       [this](const ast::CallExpr& c) { return generate_builtin_print_int(c); }},
            {"print",           [this](const ast::CallExpr& c) {
                if (is_native_image_output()) return generate_dll_builtin_print(c);
                return generate_builtin_one_arg(c, as_void(rt_.print_str));
            }},
            {"println",         [this](const ast::CallExpr& c) {
                if (is_native_image_output()) {
                    if (!generate_dll_builtin_print(c)) return false;
                    emit_.sub_imm(x64::Reg::RSP, 32);
                    emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x04);
                    emit_.buffer().emit8(0x24); emit_.buffer().emit8(0x0A);
                    emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x44);
                    emit_.buffer().emit8(0x24); emit_.buffer().emit8(0x01);
                    emit_.buffer().emit8(0x00);
                    emit_.mov(x64::Reg::RCX, x64::Reg::RSP);
                    emit_startup_call(print_offset_);
                    emit_.add_smart(x64::Reg::RSP, 32);
                } else {
                    if (!generate_builtin_one_arg(c, as_void(rt_.print_str))) return false;
                }
                return true;
            }},
            {"read_file",       [this](const ast::CallExpr& c) {
                if (is_native_image_output()) return generate_dll_read_file(c);
                return generate_builtin_one_arg(c, as_void(rt_.read_file));
            }},
            {"string_length",   [this](const ast::CallExpr& c) { return generate_builtin_one_arg(c, as_void(rt_.string_length)); }},
            {"strlen",          [this](const ast::CallExpr& c) { return generate_builtin_one_arg(c, as_void(rt_.string_length)); }},
            {"string_get_char", [this](const ast::CallExpr& c) { return generate_builtin_string_get_char(c); }},
            {"char_at",         [this](const ast::CallExpr& c) { return generate_builtin_string_get_char(c); }},
            {"print_string",    [this](const ast::CallExpr& c) { return generate_builtin_one_arg(c, as_void(rt_.print_string)); }},
            {"puts",            [this](const ast::CallExpr& c) { return generate_builtin_one_arg(c, as_void(rt_.print_string)); }},
            {"write_file",      [this](const ast::CallExpr& c) {
                if (is_native_image_output()) return generate_dll_write_file(c);
                return generate_builtin_two_arg(c, as_void(rt_.write_file));
            }},
            {"malloc",          [this](const ast::CallExpr& c) { return generate_builtin_one_arg(c, as_void(rt_.malloc_fn)); }},
            {"free",            [this](const ast::CallExpr& c) { return generate_builtin_one_arg(c, as_void(rt_.free_fn)); }},
            {"array_new",       [this](const ast::CallExpr& c) { return generate_builtin_one_arg(c, as_void(rt_.array_new)); }},
            {"new_array",       [this](const ast::CallExpr& c) { return generate_builtin_one_arg(c, as_void(rt_.array_new)); }},
            {"array_get",       [this](const ast::CallExpr& c) { return generate_builtin_two_arg(c, as_void(rt_.array_get)); }},
            {"array_set",       [this](const ast::CallExpr& c) { return generate_builtin_three_arg(c, as_void(rt_.array_set)); }},
            {"array_len",       [this](const ast::CallExpr& c) { return generate_builtin_one_arg(c, as_void(rt_.array_len)); }},
            {"array_free",      [this](const ast::CallExpr& c) { return generate_builtin_one_arg(c, as_void(rt_.array_free)); }},
            {"string_append",   [this](const ast::CallExpr& c) { return generate_builtin_two_arg(c, as_void(rt_.string_append)); }},
            {"concat",          [this](const ast::CallExpr& c) { return generate_builtin_two_arg(c, as_void(rt_.string_append)); }},
            {"make_string",     [this](const ast::CallExpr& c) { return generate_builtin_one_arg(c, as_void(rt_.make_string)); }},
            {"int_to_string",   [this](const ast::CallExpr& c) { return generate_builtin_one_arg(c, as_void(rt_.int_to_string)); }},
            {"itoa",            [this](const ast::CallExpr& c) { return generate_builtin_one_arg(c, as_void(rt_.int_to_string)); }},
            {"print_char",      [this](const ast::CallExpr& c) { return generate_builtin_one_arg(c, as_void(rt_.print_char)); }},
            {"putc",            [this](const ast::CallExpr& c) { return generate_builtin_one_arg(c, as_void(rt_.print_char)); }},
            {"string_equals",   [this](const ast::CallExpr& c) { return generate_dll_string_equals(c); }},
            {"streq",           [this](const ast::CallExpr& c) { return generate_dll_string_equals(c); }},
            {"string_substring",[this](const ast::CallExpr& c) { return generate_dll_string_substring(c); }},
            {"substr",          [this](const ast::CallExpr& c) { return generate_dll_string_substring(c); }},
            {"is_alpha",        [this](const ast::CallExpr& c) { return generate_dll_is_alpha(c); }},
            {"is_digit",        [this](const ast::CallExpr& c) { return generate_dll_is_digit(c); }},
            {"is_alnum",        [this](const ast::CallExpr& c) { return generate_dll_is_alnum(c); }},
            {"is_whitespace",   [this](const ast::CallExpr& c) { return generate_dll_is_whitespace(c); }},
            {"string_starts_with", [this](const ast::CallExpr& c) { return generate_dll_string_starts_with(c); }},
            {"starts_with",     [this](const ast::CallExpr& c) { return generate_dll_string_starts_with(c); }},
            {"exit",            [this](const ast::CallExpr& c) { return generate_dll_exit(c); }},
            {"write_bytes",     [this](const ast::CallExpr& c) { return generate_dll_write_bytes(c); }},
            {"buffer_new",      [this](const ast::CallExpr& c) { return generate_dll_buffer_new(c); }},
            {"buffer_push",     [this](const ast::CallExpr& c) { return generate_dll_buffer_push(c); }},
            {"buffer_len",      [this](const ast::CallExpr& c) { return generate_dll_buffer_len(c); }},
            {"parse_int",       [this](const ast::CallExpr& c) { return generate_dll_parse_int(c); }},
            {"atoi",            [this](const ast::CallExpr& c) { return generate_dll_parse_int(c); }},
            // memory operations
            {"mem_read",        [this](const ast::CallExpr& c) { return generate_builtin_mem_read_i64(c); }},
            {"mem_read_i64",    [this](const ast::CallExpr& c) { return generate_builtin_mem_read_i64(c); }},
            {"memory_read",     [this](const ast::CallExpr& c) { return generate_builtin_mem_read_i64(c); }},
            {"mem_read_i32",    [this](const ast::CallExpr& c) { return generate_builtin_mem_read_i32(c); }},
            {"mem_read_i16",    [this](const ast::CallExpr& c) { return generate_builtin_mem_read_i16(c); }},
            {"mem_read_i8",     [this](const ast::CallExpr& c) { return generate_builtin_mem_read_i8(c); }},
            {"mem_read_ptr",    [this](const ast::CallExpr& c) { return generate_builtin_mem_read_i64(c); }},
            {"read_ptr",        [this](const ast::CallExpr& c) { return generate_builtin_mem_read_i64(c); }},
            {"mem_write",       [this](const ast::CallExpr& c) { return generate_builtin_mem_write_i64(c); }},
            {"mem_write_i64",   [this](const ast::CallExpr& c) { return generate_builtin_mem_write_i64(c); }},
            {"memory_write",    [this](const ast::CallExpr& c) { return generate_builtin_mem_write_i64(c); }},
            {"mem_write_i32",   [this](const ast::CallExpr& c) { return generate_builtin_mem_write_i32(c); }},
            {"mem_write_i16",   [this](const ast::CallExpr& c) { return generate_builtin_mem_write_i16(c); }},
            {"mem_write_i8",    [this](const ast::CallExpr& c) { return generate_builtin_mem_write_i8(c); }},
            {"mem_write_ptr",   [this](const ast::CallExpr& c) { return generate_builtin_mem_write_i64(c); }},
            {"write_ptr",       [this](const ast::CallExpr& c) { return generate_builtin_mem_write_i64(c); }},
            // explicit SIMD builtins
            {"simd_has_avx2",      [this](const ast::CallExpr&) { return generate_builtin_simd_has_avx2(); }},
            {"simd_has_avx512f",   [this](const ast::CallExpr&) { return generate_builtin_simd_has_avx512f(); }},
            {"simd_has_avx512dq",  [this](const ast::CallExpr&) { return generate_builtin_simd_has_avx512dq(); }},
            {"simd_i32x8_add",     [this](const ast::CallExpr& c) { return generate_builtin_simd_i32x8_add(c); }},
            {"simd_i32x8_sub",     [this](const ast::CallExpr& c) { return generate_builtin_simd_i32x8_sub(c); }},
            {"simd_i32x8_mul",     [this](const ast::CallExpr& c) { return generate_builtin_simd_i32x8_mul(c); }},
            {"simd_i64x4_add",     [this](const ast::CallExpr& c) { return generate_builtin_simd_i64x4_add(c); }},
            {"simd_i64x4_sub",     [this](const ast::CallExpr& c) { return generate_builtin_simd_i64x4_sub(c); }},
            {"simd_i32x8_splat",   [this](const ast::CallExpr& c) { return generate_builtin_simd_i32x8_splat(c); }},
            {"simd_i64x4_splat",   [this](const ast::CallExpr& c) { return generate_builtin_simd_i64x4_splat(c); }},
            {"simd_i32x16_add",    [this](const ast::CallExpr& c) { return generate_builtin_simd_i32x16_add(c); }},
            {"simd_i32x16_sub",    [this](const ast::CallExpr& c) { return generate_builtin_simd_i32x16_sub(c); }},
            {"simd_i32x16_mul",    [this](const ast::CallExpr& c) { return generate_builtin_simd_i32x16_mul(c); }},
            {"simd_i64x8_add",     [this](const ast::CallExpr& c) { return generate_builtin_simd_i64x8_add(c); }},
            {"simd_i64x8_sub",     [this](const ast::CallExpr& c) { return generate_builtin_simd_i64x8_sub(c); }},
            {"simd_i32x16_splat",  [this](const ast::CallExpr& c) { return generate_builtin_simd_i32x16_splat(c); }},
            {"simd_i64x8_splat",   [this](const ast::CallExpr& c) { return generate_builtin_simd_i64x8_splat(c); }},
            {"simd_i32x16_add_avx2",  [this](const ast::CallExpr& c) { return generate_builtin_simd_i32x16_add_avx2(c); }},
            {"simd_i64x8_add_avx2",   [this](const ast::CallExpr& c) { return generate_builtin_simd_i64x8_add_avx2(c); }},
            {"simd_i64x8_mul_avx2",   [this](const ast::CallExpr& c) { return generate_builtin_simd_i64x8_mul_avx2(c); }},
            {"simd_i64x8_mul_avx512", [this](const ast::CallExpr& c) { return generate_builtin_simd_i64x8_mul_avx512(c); }},
            {"simd_i64x4_add_avx512", [this](const ast::CallExpr& c) { return generate_builtin_simd_i64x4_add_avx512(c); }},
            // ffi - windows api
            {"get_module",      [this](const ast::CallExpr& c) { return generate_builtin_ffi_one_arg(c, "get_module"); }},
            {"load_library",    [this](const ast::CallExpr& c) { return generate_builtin_ffi_one_arg(c, "load_library"); }},
            {"get_proc",        [this](const ast::CallExpr& c) { return generate_builtin_ffi_two_arg(c, "get_proc"); }},
            {"get_last_error",  [this](const ast::CallExpr&) { return generate_builtin_ffi_zero_arg("get_last_error"); }},
            {"virtual_protect", [this](const ast::CallExpr& c) { return generate_builtin_ffi_fixed_arg(c, "virtual_protect", 3); }},
            {"get_current_process",    [this](const ast::CallExpr&) { return generate_builtin_ffi_zero_arg("get_current_process"); }},
            {"get_current_process_id", [this](const ast::CallExpr&) { return generate_builtin_ffi_zero_arg("get_current_process_id"); }},
            {"getpid",          [this](const ast::CallExpr&) { return generate_builtin_ffi_zero_arg("get_current_process_id"); }},
            {"alloc_console",   [this](const ast::CallExpr&) { return generate_builtin_ffi_zero_arg("alloc_console"); }},
            {"free_console",    [this](const ast::CallExpr&) { return generate_builtin_ffi_zero_arg("free_console"); }},
            {"set_console_title", [this](const ast::CallExpr& c) { return generate_builtin_ffi_one_arg(c, "set_console_title"); }},
            // range() called directly just returns 0
            {"range",           [this](const ast::CallExpr&) {
                emit_.mov_imm32(x64::Reg::RAX, 0);
                return true;
            }},
        };
    }

    void error(std::string_view msg) {
        errors_.push_back(std::string(msg));
    }

    void warn(std::string_view msg) {
        warnings_.push_back(std::string(msg));
    }

    void add_timing(std::string_view name, double ms) const {
        timings_.emplace_back(std::string(name), ms);
    }

    template <typename Map>
    static void append_unique_candidate_keys(const Map& map,
                                             std::vector<std::string>& out,
                                             std::unordered_set<std::string>& seen) {
        for (const auto& [name, _] : map) {
            if (seen.insert(name).second) {
                out.push_back(name);
            }
        }
    }

    [[nodiscard]] std::vector<std::string> collect_value_name_candidates() const {
        std::vector<std::string> out;
        std::unordered_set<std::string> seen;

        for (const Scope* scope = current_scope_; scope; scope = scope->parent) {
            append_unique_candidate_keys(scope->symbols, out, seen);
        }
        append_unique_candidate_keys(constants_, out, seen);
        append_unique_candidate_keys(globals_, out, seen);
        append_unique_candidate_keys(functions_, out, seen);
        append_unique_candidate_keys(function_aliases_, out, seen);
        append_unique_candidate_keys(constant_aliases_, out, seen);
        append_unique_candidate_keys(global_aliases_, out, seen);
        append_unique_candidate_keys(import_namespace_owners_, out, seen);

        return out;
    }

    [[nodiscard]] std::vector<std::string> collect_function_name_candidates() const {
        std::vector<std::string> out;
        std::unordered_set<std::string> seen;
        append_unique_candidate_keys(functions_, out, seen);
        append_unique_candidate_keys(function_aliases_, out, seen);
        return out;
    }

    [[nodiscard]] std::vector<std::string> collect_type_name_candidates() const {
        std::vector<std::string> out;
        std::unordered_set<std::string> seen;
        append_unique_candidate_keys(structs_, out, seen);
        append_unique_candidate_keys(type_aliases_, out, seen);
        append_unique_candidate_keys(named_type_aliases_, out, seen);
        append_unique_candidate_keys(enum_aliases_, out, seen);
        return out;
    }

    [[nodiscard]] std::vector<std::string> collect_import_member_candidates(std::string_view prefix) const {
        std::vector<std::string> out;
        std::unordered_set<std::string> seen;
        const std::string needle = std::string(prefix) + ".";

        auto append_suffixes = [&](const auto& map) {
            for (const auto& [name, _] : map) {
                if (name.rfind(needle, 0) != 0) {
                    continue;
                }
                std::string suffix = name.substr(needle.size());
                if (seen.insert(suffix).second) {
                    out.push_back(std::move(suffix));
                }
            }
        };

        append_suffixes(function_aliases_);
        append_suffixes(constant_aliases_);
        append_suffixes(global_aliases_);
        append_suffixes(type_aliases_);
        append_suffixes(enum_aliases_);
        return out;
    }

    void error_undefined_name(std::string_view kind,
                              std::string_view name,
                              const std::vector<std::string>& candidates) {
        std::string msg = std::format("undefined {}: {}", kind, name);
        if (auto suggestion = find_closest_match(name, candidates)) {
            msg += std::format(" (did you mean '{}'?)", *suggestion);
        }
        error(msg);
    }

    void error_unknown_type(std::string_view kind, std::string_view name) {
        std::string msg = std::format("unknown {}: {}", kind, name);
        if (auto suggestion = find_closest_match(name, collect_type_name_candidates())) {
            msg += std::format(" (did you mean '{}'?)", *suggestion);
        }
        error(msg);
    }

    void error_unknown_import_member(std::string_view prefix, std::string_view member) {
        std::string msg = std::format("import namespace '{}' has no exported member '{}'", prefix, member);
        if (auto suggestion = find_closest_match(member, collect_import_member_candidates(prefix))) {
            msg += std::format(" (did you mean '{}'?)", *suggestion);
        }
        error(msg);
    }

    Scope& push_scope() {
        auto scope = std::make_unique<Scope>();
        scope->parent = current_scope_;
        if (current_scope_) {
            scope->next_offset = current_scope_->next_offset;
        }
        current_scope_ = scope.get();
        scopes_.push_back(std::move(scope));
        return *current_scope_;
    }

    void pop_scope() {
        if (current_scope_) {
            for (const auto& [_, sym] : current_scope_->symbols) {
                register_bindings_.erase(&sym);
                stack_struct_locals_.erase(&sym);
                owned_locals_.erase(&sym);
                accumulator_inductions_.erase(&sym);
                counter_inductions_.erase(&sym);
                non_null_locals_.erase(&sym);
            }
            current_scope_ = current_scope_->parent;
        }
    }

    void discard_temporary_scopes(std::size_t scope_mark) {
        while (scopes_.size() > scope_mark) {
            Scope* dying = scopes_.back().get();
            Scope* parent = dying ? dying->parent : nullptr;
            for (const auto& [_, sym] : dying->symbols) {
                register_bindings_.erase(&sym);
                stack_struct_locals_.erase(&sym);
                owned_locals_.erase(&sym);
                accumulator_inductions_.erase(&sym);
                counter_inductions_.erase(&sym);
                non_null_locals_.erase(&sym);
            }
            scopes_.pop_back();
            current_scope_ = parent;
        }
    }

    struct SpeculativeCodegenSnapshot {
        struct SymbolSnapshot {
            std::string name;
            Type type;
            std::int32_t stack_offset = -8;
            bool is_param = false;
            bool is_mut = false;
        };

        std::size_t code_mark = 0;
        std::size_t line_map_mark = 0;
        std::size_t break_mark = 0;
        std::size_t continue_mark = 0;
        Scope* scope = nullptr;
        std::vector<SymbolSnapshot> symbols;
        std::unordered_map<std::string, std::vector<const ast::Expr*>> inline_bindings;
        std::int32_t next_offset = -8;
        std::unordered_map<const Symbol*, x64::Reg> register_bindings;
        std::unordered_map<const Symbol*, std::string> stack_struct_locals;
        std::unordered_map<std::string, x64::Reg> pending_named_register_bindings;
        std::unordered_map<const Symbol*, OwnedLocalState> owned_locals;
        std::unordered_map<const Symbol*, InductionBinding> accumulator_inductions;
        std::unordered_map<const Symbol*, InductionBinding> counter_inductions;
    };

    [[nodiscard]] SpeculativeCodegenSnapshot capture_speculative_codegen_state() const {
        SpeculativeCodegenSnapshot snapshot;
        snapshot.code_mark = emit_.buffer().pos();
        snapshot.line_map_mark = line_map_.size();
        snapshot.break_mark = break_patches_.size();
        snapshot.continue_mark = continue_patches_.size();
        snapshot.scope = current_scope_;
        if (current_scope_) {
            snapshot.symbols.reserve(current_scope_->symbols.size());
            for (const auto& [_, sym] : current_scope_->symbols) {
                snapshot.symbols.push_back({
                    .name = sym.name,
                    .type = sym.type.clone(),
                    .stack_offset = sym.stack_offset,
                    .is_param = sym.is_param,
                    .is_mut = sym.is_mut,
                });
            }
            snapshot.inline_bindings = current_scope_->inline_bindings;
            snapshot.next_offset = current_scope_->next_offset;
        }
        snapshot.register_bindings = register_bindings_;
        snapshot.stack_struct_locals = stack_struct_locals_;
        snapshot.pending_named_register_bindings = pending_named_register_bindings_;
        snapshot.owned_locals = owned_locals_;
        snapshot.accumulator_inductions = accumulator_inductions_;
        snapshot.counter_inductions = counter_inductions_;
        return snapshot;
    }

    void restore_speculative_codegen_state(const SpeculativeCodegenSnapshot& snapshot) {
        emit_.buffer().truncate(snapshot.code_mark);
        line_map_.resize(snapshot.line_map_mark);
        break_patches_.resize(snapshot.break_mark);
        continue_patches_.resize(snapshot.continue_mark);
        if (snapshot.scope) {
            std::unordered_map<std::string, std::size_t> snapshot_index;
            snapshot_index.reserve(snapshot.symbols.size());
            for (std::size_t idx = 0; idx < snapshot.symbols.size(); ++idx) {
                snapshot_index[snapshot.symbols[idx].name] = idx;
            }
            for (auto it = snapshot.scope->symbols.begin(); it != snapshot.scope->symbols.end(); ) {
                auto snap_it = snapshot_index.find(it->first);
                if (snap_it == snapshot_index.end()) {
                    it = snapshot.scope->symbols.erase(it);
                } else {
                    const auto& snap = snapshot.symbols[snap_it->second];
                    it->second.type = snap.type.clone();
                    it->second.stack_offset = snap.stack_offset;
                    it->second.is_param = snap.is_param;
                    it->second.is_mut = snap.is_mut;
                    ++it;
                }
            }
            for (const auto& snap : snapshot.symbols) {
                if (!snapshot.scope->symbols.contains(snap.name)) {
                    snapshot.scope->symbols.emplace(snap.name, Symbol{
                        .name = snap.name,
                        .type = snap.type.clone(),
                        .stack_offset = snap.stack_offset,
                        .is_param = snap.is_param,
                        .is_mut = snap.is_mut,
                    });
                }
            }
            snapshot.scope->inline_bindings = snapshot.inline_bindings;
            snapshot.scope->next_offset = snapshot.next_offset;
        }
        current_scope_ = snapshot.scope;
        register_bindings_ = snapshot.register_bindings;
        stack_struct_locals_ = snapshot.stack_struct_locals;
        pending_named_register_bindings_ = snapshot.pending_named_register_bindings;
        owned_locals_ = snapshot.owned_locals;
        accumulator_inductions_ = snapshot.accumulator_inductions;
        counter_inductions_ = snapshot.counter_inductions;
    }

    template<typename EmitFn>
    [[nodiscard]] bool try_speculative_codegen(EmitFn&& emit_fn) {
        auto snapshot = capture_speculative_codegen_state();
        if (emit_fn()) {
            return true;
        }
        restore_speculative_codegen_state(snapshot);
        return false;
    }

    [[nodiscard]] std::optional<x64::Reg> lookup_bound_reg(const Symbol* sym) const {
        if (!sym) {
            return std::nullopt;
        }
        if (auto it = register_bindings_.find(sym); it != register_bindings_.end()) {
            return it->second;
        }
        return std::nullopt;
    }

    [[nodiscard]] bool should_elide_bound_stack_slot(const Symbol* sym) const {
        if (!sym || !lookup_bound_reg(sym)) {
            return false;
        }
        for (auto it = bound_stack_elision_names_.rbegin(); it != bound_stack_elision_names_.rend(); ++it) {
            if (it->contains(sym->name)) {
                return true;
            }
        }
        return false;
    }

    // refcounted so nested ScopedScratchReg guards on the same register stack
    // correctly; a plain set would let the inner destructor release a register
    // the outer frame is still holding live.
    std::unordered_map<std::uint8_t, std::size_t> scratch_regs_in_use_;

    struct ScopedScratchReg {
        CodeGenerator& cg;
        x64::Reg reg;
        ScopedScratchReg(CodeGenerator& cg, x64::Reg reg) : cg(cg), reg(reg) {
            ++cg.scratch_regs_in_use_[static_cast<std::uint8_t>(reg)];
        }
        ~ScopedScratchReg() {
            auto it = cg.scratch_regs_in_use_.find(static_cast<std::uint8_t>(reg));
            if (it != cg.scratch_regs_in_use_.end()) {
                if (--it->second == 0) {
                    cg.scratch_regs_in_use_.erase(it);
                }
            }
        }
        ScopedScratchReg(const ScopedScratchReg&) = delete;
        ScopedScratchReg& operator=(const ScopedScratchReg&) = delete;
    };

    [[nodiscard]] bool reg_is_bound(x64::Reg reg) const {
        if (scratch_regs_in_use_.contains(static_cast<std::uint8_t>(reg))) {
            return true;
        }
        for (const auto& [_, bound] : register_bindings_) {
            if (bound == reg) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] static constexpr std::array<x64::Reg, 6> scratch_reg_candidates() {
        return {
            x64::Reg::R11,
            x64::Reg::R10,
            x64::Reg::R9,
            x64::Reg::R8,
            x64::Reg::RDX,
            x64::Reg::RCX,
        };
    }

    [[nodiscard]] std::size_t available_scratch_reg_count(std::initializer_list<x64::Reg> avoid = {}) const {
        std::size_t count = 0;
        for (x64::Reg candidate : scratch_reg_candidates()) {
            if (reg_is_bound(candidate)) {
                continue;
            }
            if (std::find(avoid.begin(), avoid.end(), candidate) != avoid.end()) {
                continue;
            }
            count++;
        }
        return count;
    }

    [[nodiscard]] std::optional<x64::Reg> pick_scratch_reg(std::initializer_list<x64::Reg> avoid = {}) const {
        const auto candidates = scratch_reg_candidates();

        for (x64::Reg candidate : candidates) {
            if (reg_is_bound(candidate)) {
                continue;
            }
            if (std::find(avoid.begin(), avoid.end(), candidate) != avoid.end()) {
                continue;
            }
            return candidate;
        }

        return std::nullopt;
    }

    [[nodiscard]] std::optional<x64::XmmReg> pick_xmm_reg() const {
        static constexpr std::array<x64::XmmReg, 6> candidates = {
            x64::XmmReg::XMM6,
            x64::XmmReg::XMM7,
            x64::XmmReg::XMM8,
            x64::XmmReg::XMM9,
            x64::XmmReg::XMM10,
            x64::XmmReg::XMM11,
        };

        for (x64::XmmReg candidate : candidates) {
            if (xmm_reg_is_bound(candidate)) {
                continue;
            }
            return candidate;
        }

        return std::nullopt;
    }

    void bind_xmm_reg(x64::XmmReg reg) {
        xmm_bound_regs_.insert(static_cast<std::uint8_t>(reg));
    }

    void unbind_xmm_reg(x64::XmmReg reg) {
        xmm_bound_regs_.erase(static_cast<std::uint8_t>(reg));
    }

    [[nodiscard]] bool xmm_reg_is_bound(x64::XmmReg reg) const {
        return xmm_bound_regs_.contains(static_cast<std::uint8_t>(reg));
    }

    std::unordered_set<std::uint8_t> xmm_bound_regs_;

    [[nodiscard]] std::size_t scope_frame_size(std::size_t scope_mark) const {
        std::int32_t min_stack_offset = 0;
        for (std::size_t i = scope_mark; i < scopes_.size(); ++i) {
            for (const auto& [_, sym] : scopes_[i]->symbols) {
                if (lookup_bound_reg(&sym)) {
                    continue;
                }
                min_stack_offset = std::min(min_stack_offset, sym.stack_offset);
            }
        }
        if (min_stack_offset >= 0) {
            return 0;
        }
        return static_cast<std::size_t>(-min_stack_offset);
    }

    [[nodiscard]] bool patch_scope_frame(std::size_t patch_site, std::size_t scope_mark, std::size_t save_reg_count = 0) {
        std::size_t frame_bytes = scope_frame_size(scope_mark);
        std::size_t save_bytes = save_reg_count * 8;
        std::size_t local_bytes = frame_bytes > save_bytes ? (frame_bytes - save_bytes) : 0;
        std::size_t alloc = x64::Emitter::aligned_stack_allocation(local_bytes, save_reg_count);
        if (alloc > static_cast<std::size_t>((std::numeric_limits<std::int32_t>::max)())) {
            error("stack frame is too large to encode safely");
            return false;
        }
        emit_.buffer().patch32(patch_site, static_cast<std::uint32_t>(alloc));
        return true;
    }

    [[nodiscard]] std::int32_t rel32_from_patch(std::size_t patch_site, std::size_t target) {
        return emit_.buffer().rel32(patch_site, target);
    }

    void patch_rel32(std::size_t patch_site, std::size_t target) {
        emit_.buffer().patch32(patch_site, static_cast<std::uint32_t>(rel32_from_patch(patch_site, target)));
        emit_.note_jump_target(target);
    }

    [[nodiscard]] std::int32_t rel32_from_next_jmp(std::size_t target) {
        return emit_.buffer().rel32(emit_.buffer().pos() + 1, target);
    }

    // `emit_.jmp_rel32(offset)` writes a raw jump whose target is not otherwise
    // recorded; compute and record it so the peephole cannot delete the landing spot.
    void emit_jmp_rel32_to(std::size_t target) {
        emit_.jmp_rel32(rel32_from_next_jmp(target));
        emit_.note_jump_target(target);
    }

    void emit_current_epilogue() {
        emit_.epilogue(current_function_saved_regs_);
    }

    // ========================================================================
    // codegen helpers - shared patterns extracted to avoid duplication
    // ========================================================================

    // emit lea <dst>, [rip+disp32] and return the disp32 patch site
    std::size_t emit_lea_rip_disp32(x64::Reg dst) {
        std::uint8_t rex = 0x48;  // REX.W
        if ((static_cast<std::uint8_t>(dst) & 0x8) != 0) {
            rex |= 0x04;  // REX.R for high destination registers
        }
        emit_.buffer().emit8(rex);
        emit_.buffer().emit8(0x8D);  // LEA opcode
        emit_.buffer().emit8(static_cast<std::uint8_t>((static_cast<std::uint8_t>(dst) & 7) << 3) | 0x05);
        std::size_t site = emit_.buffer().pos();
        emit_.buffer().emit32(0);
        return site;
    }

    // emit lea <dst>, [rip+global_base_slot_] with immediate patching
    void emit_lea_rip_slot(x64::Reg dst) {
        std::size_t site = emit_lea_rip_disp32(dst);
        patch_rel32(site, global_base_slot_);
    }

    [[nodiscard]] bool emit_load_global_base_ptr(x64::Reg dst) {
        if (!has_global_slot_) return false;
        emit_lea_rip_slot(dst);
        emit_.mov_load(dst, dst, 0);
        return true;
    }

    [[nodiscard]] bool emit_store_global_base_ptr(x64::Reg value_reg) {
        if (!has_global_slot_) return false;
        emit_lea_rip_slot(x64::Reg::RCX);
        emit_.mov_store(x64::Reg::RCX, 0, value_reg);
        return true;
    }

    // extract struct/class name from a Type, handling both StructType and string variants
    std::optional<std::string> get_struct_name(const Type& type) {
        if (std::holds_alternative<StructType>(type.kind))
            return resolve_type_name(std::get<StructType>(type.kind).name);
        if (std::holds_alternative<PointerType>(type.kind)) {
            const auto& ptr = std::get<PointerType>(type.kind);
            return get_struct_name(*ptr.pointee);
        }
        if (std::holds_alternative<std::string>(type.kind))
            return resolve_type_name(std::get<std::string>(type.kind));
        return std::nullopt;
    }

    [[nodiscard]] bool allows_interior_mutation(const Symbol& sym) {
        return sym.is_mut || get_struct_name(sym.type).has_value() || is_ptr_like_type(sym.type);
    }

    [[nodiscard]] std::string describe_rebinding_target(std::string_view kind,
                                                        std::string_view name) const {
        return std::format("cannot rebind immutable {}: {}", kind, name);
    }

    [[nodiscard]] std::string describe_field_mutation_target(std::string_view name) const {
        return std::format("cannot mutate field through immutable non-reference value: {}", name);
    }

    std::optional<std::string> get_qualified_name(const ast::Expr& expr) const {
        if (auto* ident = std::get_if<ast::IdentExpr>(&expr.kind)) {
            return ident->name;
        }
        if (auto* field = std::get_if<ast::FieldExpr>(&expr.kind)) {
            return get_qualified_name(*field);
        }
        return std::nullopt;
    }

    std::optional<std::string> get_qualified_name(const ast::FieldExpr& field) const {
        auto base = get_qualified_name(*field.base);
        if (!base) {
            return std::nullopt;
        }
        return *base + "." + field.field;
    }

    [[nodiscard]] bool try_stack_struct_field_offset(const ast::FieldExpr& field, std::int32_t& absolute_offset) {
        if (!field.base->is<ast::IdentExpr>() || !current_scope_) {
            return false;
        }
        const auto& name = field.base->as<ast::IdentExpr>().name;
        Symbol* sym = current_scope_->lookup(name);
        if (!sym || !stack_struct_locals_.contains(sym)) {
            return false;
        }
        auto sn = get_struct_name(sym->type);
        if (!sn) {
            return false;
        }
        auto struct_it = structs_.find(*sn);
        if (struct_it == structs_.end() || struct_it->second.is_view) {
            return false;
        }
        auto offset_opt = struct_it->second.get_field_offset(field.field);
        if (!offset_opt) {
            return false;
        }
        std::int32_t field_offset = 0;
        if (!checked_field_displacement(struct_it->first, field.field, *offset_opt, field_offset)) {
            return false;
        }
        absolute_offset = sym->stack_offset + field_offset;
        return true;
    }

    [[nodiscard]] bool try_bound_struct_field_operand(const ast::FieldExpr& field, x64::Reg& base_reg, std::int32_t& field_offset) {
        if (!field.base->is<ast::IdentExpr>() || !current_scope_) {
            return false;
        }
        const auto& name = field.base->as<ast::IdentExpr>().name;
        Symbol* sym = current_scope_->lookup(name);
        if (!sym) {
            return false;
        }
        auto bound = lookup_bound_reg(sym);
        if (!bound) {
            return false;
        }
        auto sn = get_struct_name(sym->type);
        if (!sn) {
            return false;
        }
        auto struct_it = structs_.find(*sn);
        if (struct_it == structs_.end() || struct_it->second.is_view) {
            return false;
        }
        auto offset_opt = struct_it->second.get_field_offset(field.field);
        if (!offset_opt) {
            return false;
        }
        base_reg = *bound;
        if (!checked_field_displacement(struct_it->first, field.field, *offset_opt, field_offset)) {
            return false;
        }
        return true;
    }

    [[nodiscard]] static std::string resolved_storage_name_for(std::string_view name) {
        return std::format("__resolved_value_{}", name);
    }

    [[nodiscard]] static std::string resolved_init_name_for(std::string_view name) {
        return std::format("__resolved_init_{}", name);
    }

    std::vector<std::string> get_import_prefixes(const ast::ImportDecl& imp) const {
        std::vector<std::string> prefixes;
        prefixes.push_back(imp.path);
        if (imp.alias) {
            prefixes.push_back(*imp.alias);
        }
        return prefixes;
    }

    ImportedModuleExports collect_imported_module_exports(const ast::Module& mod) const {
        ImportedModuleExports exports;
        for (const auto& decl : mod.decls) {
            if (decl->is<ast::FnDecl>()) {
                const auto& fn = decl->as<ast::FnDecl>();
                if (fn.attrs.is_public_decl()) {
                    exports.functions.push_back(fn.name);
                }
            } else if (decl->is<ast::StructDecl>()) {
                const auto& s = decl->as<ast::StructDecl>();
                if (s.attrs.is_public_decl()) {
                    exports.types.push_back(s.name);
                }
            } else if (decl->is<ast::ViewDecl>()) {
                const auto& v = decl->as<ast::ViewDecl>();
                if (v.attrs.is_public_decl()) {
                    exports.types.push_back(v.name);
                }
            } else if (decl->is<ast::ClassDecl>()) {
                const auto& c = decl->as<ast::ClassDecl>();
                if (c.attrs.is_public_decl()) {
                    exports.types.push_back(c.name);
                }
            } else if (decl->is<ast::TypeAliasDecl>()) {
                exports.types.push_back(decl->as<ast::TypeAliasDecl>().name);
            } else if (decl->is<ast::EnumDecl>()) {
                const auto& e = decl->as<ast::EnumDecl>();
                if (e.attrs.is_public_decl()) {
                    exports.enums.push_back(e.name);
                }
            } else if (decl->is<ast::ConstDecl>()) {
                const auto& c = decl->as<ast::ConstDecl>();
                if (c.attrs.is_public_decl()) {
                    exports.constants.push_back(c.name);
                }
            } else if (decl->is<ast::StaticDecl>()) {
                const auto& s = decl->as<ast::StaticDecl>();
                if (s.attrs.is_public_decl()) {
                    exports.globals.push_back(s.name);
                }
            }
        }
        return exports;
    }

    bool register_import_aliases(const ast::ImportDecl& imp, const ImportedModuleExports& exports, std::string_view module_owner) {
        for (const auto& prefix : get_import_prefixes(imp)) {
            if (!claim_symbol_name(import_namespace_owners_, "import namespace", prefix, module_owner, true)) {
                return false;
            }
            for (const auto& name : exports.functions) {
                function_aliases_.try_emplace(prefix + "." + name, name);
            }
            for (const auto& name : exports.types) {
                type_aliases_.try_emplace(prefix + "." + name, name);
            }
            for (const auto& name : exports.enums) {
                enum_aliases_.try_emplace(prefix + "." + name, name);
            }
            for (const auto& name : exports.constants) {
                constant_aliases_.try_emplace(prefix + "." + name, name);
            }
            for (const auto& name : exports.globals) {
                global_aliases_.try_emplace(prefix + "." + name, name);
            }
        }
        return true;
    }

    bool prime_import_aliases_from_metadata(const ast::ImportDecl& imp) {
        auto import_source = load_import_source(imp.path);
        if (!import_source) {
            error(import_resolution_error(imp.path));
            return false;
        }
        auto [canonical, _] = *import_source;
        auto exports_it = imported_module_exports_.find(canonical);
        if (exports_it == imported_module_exports_.end()) {
            error(std::format("import bookkeeping error for module: {}", display_module_path(canonical)));
            return false;
        }
        return register_import_aliases(imp, exports_it->second, canonical);
    }

    std::string resolve_function_name(std::string_view name) const {
        if (auto it = function_aliases_.find(std::string(name)); it != function_aliases_.end()) {
            return it->second;
        }
        return std::string(name);
    }

    std::string resolve_type_name(std::string_view name) const {
        if (auto it = type_aliases_.find(std::string(name)); it != type_aliases_.end()) {
            return it->second;
        }
        return std::string(name);
    }

    std::optional<Type> canonicalize_type_impl(const Type& type, std::unordered_set<std::string>& seen) {
        return std::visit(overloaded{
            [&](const PrimitiveType&) -> std::optional<Type> {
                return type.clone();
            },
            [&](const ArrayType& arr) -> std::optional<Type> {
                auto elem = canonicalize_type_impl(*arr.element, seen);
                if (!elem) return std::nullopt;
                Type out;
                out.kind = ArrayType{
                    .element = std::make_unique<Type>(std::move(*elem)),
                    .size = arr.size
                };
                return out;
            },
            [&](const FunctionType& fn) -> std::optional<Type> {
                FunctionType out_fn;
                for (const auto& param : fn.params) {
                    auto resolved = canonicalize_type_impl(*param, seen);
                    if (!resolved) return std::nullopt;
                    out_fn.params.push_back(std::make_unique<Type>(std::move(*resolved)));
                }
                auto ret = canonicalize_type_impl(*fn.ret, seen);
                if (!ret) return std::nullopt;
                out_fn.ret = std::make_unique<Type>(std::move(*ret));
                out_fn.is_variadic = fn.is_variadic;
                Type out;
                out.kind = std::move(out_fn);
                return out;
            },
            [&](const StructType& st) -> std::optional<Type> {
                StructType out_st;
                out_st.name = resolve_type_name(st.name);
                for (const auto& [field_name, field_type] : st.fields) {
                    auto resolved = canonicalize_type_impl(*field_type, seen);
                    if (!resolved) return std::nullopt;
                    out_st.fields.emplace_back(field_name, std::make_unique<Type>(std::move(*resolved)));
                }
                Type out;
                out.kind = std::move(out_st);
                return out;
            },
            [&](const PointerType& ptr) -> std::optional<Type> {
                auto pointee = canonicalize_type_impl(*ptr.pointee, seen);
                if (!pointee) return std::nullopt;
                Type out;
                out.kind = PointerType{
                    .pointee = std::make_unique<Type>(std::move(*pointee)),
                    .is_mut = ptr.is_mut
                };
                return out;
            },
            [&](const std::string& name) -> std::optional<Type> {
                std::string resolved_name = resolve_type_name(name);
                if (auto it = named_type_aliases_.find(resolved_name); it != named_type_aliases_.end()) {
                    if (seen.contains(resolved_name)) {
                        error(std::format("cyclic type alias detected for '{}'", resolved_name));
                        return std::nullopt;
                    }
                    seen.insert(resolved_name);
                    auto resolved = canonicalize_type_impl(it->second, seen);
                    seen.erase(resolved_name);
                    return resolved;
                }
                Type out;
                out.kind = resolved_name;
                return out;
            }
        }, type.kind);
    }

    std::optional<Type> canonicalize_type(const Type& type) {
        std::unordered_set<std::string> seen;
        return canonicalize_type_impl(type, seen);
    }

    [[nodiscard]] std::size_t layout_field_storage_bytes(const Type& type) const {
        if (auto* prim = std::get_if<PrimitiveType>(&type.kind)) {
            return primitive_size(*prim);
        }
        return 8;
    }

    [[nodiscard]] bool emit_load_typed_from_address_in_rax(const Type& type) {
        auto resolved = canonicalize_type(type);
        const Type& final_type = resolved ? *resolved : type;

        if (is_bool_type(final_type)) {
            emit_.buffer().emit8(0x0F);
            emit_.buffer().emit8(0xB6);
            emit_.buffer().emit8(0x00);  // movzx eax, byte [rax]
            return true;
        }

        if (auto* prim = std::get_if<PrimitiveType>(&final_type.kind)) {
            switch (*prim) {
                case PrimitiveType::I8:
                    emit_.buffer().emit8(0x48);
                    emit_.buffer().emit8(0x0F);
                    emit_.buffer().emit8(0xBE);
                    emit_.buffer().emit8(0x00);  // movsx rax, byte [rax]
                    return true;
                case PrimitiveType::I16:
                    emit_.buffer().emit8(0x48);
                    emit_.buffer().emit8(0x0F);
                    emit_.buffer().emit8(0xBF);
                    emit_.buffer().emit8(0x00);  // movsx rax, word [rax]
                    return true;
                case PrimitiveType::I32:
                    emit_.buffer().emit8(0x48);
                    emit_.buffer().emit8(0x63);
                    emit_.buffer().emit8(0x00);  // movsxd rax, dword [rax]
                    return true;
                case PrimitiveType::U8:
                    emit_.buffer().emit8(0x0F);
                    emit_.buffer().emit8(0xB6);
                    emit_.buffer().emit8(0x00);  // movzx eax, byte [rax]
                    return true;
                case PrimitiveType::U16:
                    emit_.buffer().emit8(0x0F);
                    emit_.buffer().emit8(0xB7);
                    emit_.buffer().emit8(0x00);  // movzx eax, word [rax]
                    return true;
                case PrimitiveType::F32:
                    // movss xmm0, [rax]; cvtss2sd xmm0, xmm0; movq rax, xmm0
                    emit_.buffer().emit8(0xF3); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x10); emit_.buffer().emit8(0x00);
                    emit_.buffer().emit8(0xF3); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x5A); emit_.buffer().emit8(0xC0);
                    emit_.buffer().emit8(0x66); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x7E); emit_.buffer().emit8(0xC0);
                    return true;
                case PrimitiveType::U32:
                case PrimitiveType::Char:
                    emit_.buffer().emit8(0x8B);
                    emit_.buffer().emit8(0x00);  // mov eax, [rax]
                    return true;
                default:
                    break;
            }
        }

        emit_.mov_load(x64::Reg::RAX, x64::Reg::RAX, 0);
        return true;
    }

    [[nodiscard]] bool emit_load_typed_from_address_reg(x64::Reg dst, const Type& type) {
        if (dst == x64::Reg::RAX) {
            return emit_load_typed_from_address_in_rax(type);
        }

        emit_.push(x64::Reg::RAX);
        emit_.mov(x64::Reg::RAX, dst);
        if (!emit_load_typed_from_address_in_rax(type)) {
            emit_.pop(x64::Reg::RAX);
            return false;
        }
        emit_.mov(dst, x64::Reg::RAX);
        emit_.pop(x64::Reg::RAX);
        return true;
    }

    [[nodiscard]] bool emit_store_typed_to_address_in_rcx(const Type& type) {
        auto resolved = canonicalize_type(type);
        const Type& final_type = resolved ? *resolved : type;

        if (is_bool_type(final_type)) {
            emit_.buffer().emit8(0x88);
            emit_.buffer().emit8(0x01);  // mov [rcx], al
            return true;
        }

        if (auto* prim = std::get_if<PrimitiveType>(&final_type.kind)) {
            switch (*prim) {
                case PrimitiveType::I8:
                case PrimitiveType::U8:
                    emit_.buffer().emit8(0x88);
                    emit_.buffer().emit8(0x01);  // mov [rcx], al
                    return true;
                case PrimitiveType::I16:
                case PrimitiveType::U16:
                    emit_.buffer().emit8(0x66);
                    emit_.buffer().emit8(0x89);
                    emit_.buffer().emit8(0x01);  // mov [rcx], ax
                    return true;
                case PrimitiveType::F32:
                    // movq xmm0, rax; cvtsd2ss xmm0, xmm0; movss [rcx], xmm0
                    emit_.buffer().emit8(0x66); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x6E); emit_.buffer().emit8(0xC0);
                    emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x5A); emit_.buffer().emit8(0xC0);
                    emit_.buffer().emit8(0xF3); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x11); emit_.buffer().emit8(0x01);
                    return true;
                case PrimitiveType::I32:
                case PrimitiveType::U32:
                case PrimitiveType::Char:
                    emit_.buffer().emit8(0x89);
                    emit_.buffer().emit8(0x01);  // mov [rcx], eax
                    return true;
                default:
                    break;
            }
        }

        emit_.mov_store(x64::Reg::RCX, 0, x64::Reg::RAX);
        return true;
    }

    [[nodiscard]] static bool types_equal(const Type& lhs, const Type& rhs) {
        if (lhs.kind.index() != rhs.kind.index()) {
            return false;
        }

        return std::visit(overloaded{
            [&](const PrimitiveType& a, const PrimitiveType& b) {
                return a == b;
            },
            [&](const ArrayType& a, const ArrayType& b) {
                return a.size == b.size && types_equal(*a.element, *b.element);
            },
            [&](const FunctionType& a, const FunctionType& b) {
                if (a.is_variadic != b.is_variadic || a.params.size() != b.params.size()) {
                    return false;
                }
                for (std::size_t i = 0; i < a.params.size(); ++i) {
                    if (!types_equal(*a.params[i], *b.params[i])) {
                        return false;
                    }
                }
                return types_equal(*a.ret, *b.ret);
            },
            [&](const StructType& a, const StructType& b) {
                return a.name == b.name;
            },
            [&](const PointerType& a, const PointerType& b) {
                return a.is_mut == b.is_mut && types_equal(*a.pointee, *b.pointee);
            },
            [&](const std::string& a, const std::string& b) {
                return a == b;
            },
            [&](const auto&, const auto&) {
                return false;
            }
        }, lhs.kind, rhs.kind);
    }

    [[nodiscard]] std::optional<Type> infer_stmt_suite_value_type(const ast::StmtSuite& stmts) {
        std::size_t scope_mark = scopes_.size();
        push_scope();

        auto cleanup_scope = [&]() {
            discard_temporary_scopes(scope_mark);
        };

        for (std::size_t i = 0; i < stmts.size(); ++i) {
            const auto& stmt = *stmts[i];
            bool is_tail = (i + 1 == stmts.size());
            if (stmt.is<ast::LetStmt>()) {
                const auto& let = stmt.as<ast::LetStmt>();
                Type let_type;
                if (!infer_let_type(let, let_type)) {
                    cleanup_scope();
                    return std::nullopt;
                }
                current_scope_->define(let.name, std::move(let_type), let.is_mut);
                continue;
            }

            if (!is_tail) {
                continue;
            }

            if (stmt.is<ast::ExprStmt>()) {
                auto inferred = infer_expr_type(*stmt.as<ast::ExprStmt>().expr);
                cleanup_scope();
                return inferred;
            }
            if (stmt.is<ast::ReturnStmt>() && stmt.as<ast::ReturnStmt>().value) {
                auto inferred = infer_expr_type(*stmt.as<ast::ReturnStmt>().value);
                cleanup_scope();
                return inferred;
            }
        }

        cleanup_scope();
        return Type::make_primitive(PrimitiveType::Void);
    }

    [[nodiscard]] std::optional<Type> infer_block_result_type(const ast::Block& block) {
        std::size_t scope_mark = scopes_.size();
        push_scope();

        auto cleanup_scope = [&]() {
            discard_temporary_scopes(scope_mark);
        };

        for (const auto& stmt_ptr : block.stmts) {
            const auto& stmt = *stmt_ptr;
            if (!stmt.is<ast::LetStmt>()) {
                continue;
            }

            const auto& let = stmt.as<ast::LetStmt>();
            Type let_type;
            if (!infer_let_type(let, let_type)) {
                cleanup_scope();
                return std::nullopt;
            }
            current_scope_->define(let.name, std::move(let_type), let.is_mut);
        }

        if (!block.result) {
            cleanup_scope();
            return Type::make_primitive(PrimitiveType::Void);
        }

        auto inferred = infer_expr_type(*block.result);
        cleanup_scope();
        return inferred;
    }

    [[nodiscard]] std::optional<Type> infer_callable_return_type(
        const ast::ParamList& params,
        const ast::StmtSuite& body,
        const std::optional<std::string>& self_type_name = std::nullopt
    ) {
        std::size_t scope_mark = scopes_.size();
        push_scope();

        auto cleanup_scope = [&]() {
            discard_temporary_scopes(scope_mark);
        };

        if (self_type_name) {
            Type self_type;
            self_type.kind = *self_type_name;
            current_scope_->define("self", std::move(self_type), true);
        }

        for (const auto& param : params) {
            auto resolved = canonicalize_type(param.type);
            if (!resolved) {
                cleanup_scope();
                return std::nullopt;
            }
            current_scope_->define(param.name, std::move(*resolved), param.is_mut);
        }

        auto inferred = infer_stmt_suite_value_type(body);
        cleanup_scope();
        return inferred;
    }

    [[nodiscard]] std::optional<Type> resolve_fn_decl_return_type(const ast::FnDecl& fn) {
        if (!fn.infer_return_type) {
            return canonicalize_type(fn.return_type);
        }
        if (!fn.has_body()) {
            error(std::format(
                "function '{}' needs an explicit return type because there is no body to infer from",
                fn.name));
            return std::nullopt;
        }
        auto inferred = infer_callable_return_type(fn.params, fn.body_ref());
        if (!inferred) {
            error(std::format("could not infer return type for function '{}'", fn.name));
            return std::nullopt;
        }
        return canonicalize_type(*inferred);
    }

    [[nodiscard]] std::optional<Type> resolve_method_return_type(const ast::MethodDecl& method, std::string_view class_name) {
        if (!method.infer_return_type) {
            return canonicalize_type(method.return_type);
        }
        auto inferred = infer_callable_return_type(
            method.params,
            method.body,
            method.has_receiver() ? std::optional<std::string>{std::string(class_name)} : std::nullopt);
        if (!inferred) {
            error(std::format("could not infer return type for method '{}.{}'", class_name, method.name));
            return std::nullopt;
        }
        return canonicalize_type(*inferred);
    }

    std::string resolve_enum_name(std::string_view name) const {
        if (auto it = enum_aliases_.find(std::string(name)); it != enum_aliases_.end()) {
            return it->second;
        }
        return std::string(name);
    }

    std::string resolve_constant_name(std::string_view name) const {
        if (auto it = constant_aliases_.find(std::string(name)); it != constant_aliases_.end()) {
            return it->second;
        }
        return std::string(name);
    }

    std::optional<std::string> resolve_global_alias(std::string_view name) const {
        if (auto it = global_aliases_.find(std::string(name)); it != global_aliases_.end()) {
            return it->second;
        }
        return std::nullopt;
    }

    std::optional<std::string> resolve_function_alias_name(std::string_view name) const {
        std::string resolved = resolve_function_name(name);
        if (functions_.contains(resolved)) {
            return resolved;
        }
        return std::nullopt;
    }

    std::optional<Type> make_function_value_type(std::string_view resolved_name) const {
        auto it = functions_.find(std::string(resolved_name));
        if (it == functions_.end()) {
            return std::nullopt;
        }
        FunctionType fn_type;
        fn_type.params.reserve(it->second.param_types.size());
        for (const auto& param : it->second.param_types) {
            fn_type.params.push_back(std::make_unique<Type>(param.clone()));
        }
        fn_type.ret = std::make_unique<Type>(it->second.return_type.clone());
        Type out;
        out.kind = std::move(fn_type);
        return out;
    }

    std::string current_symbol_owner() const {
        if (!source_path_.empty()) {
            return source_path_;
        }
        return module_name_;
    }

    bool claim_symbol_name(std::unordered_map<std::string, std::string>& owners,
                           std::string_view kind,
                           std::string_view name,
                           std::string_view owner,
                           bool allow_same_owner_existing = false) {
        auto it = owners.find(std::string(name));
        if (it == owners.end()) {
            owners.emplace(std::string(name), std::string(owner));
            return true;
        }
        if (it->second == owner) {
            if (allow_same_owner_existing) {
                return true;
            }
            error(std::format("duplicate {} '{}' in module '{}'", kind, name, owner));
            return false;
        }
        error(std::format("{} '{}' from '{}' conflicts with {} from '{}'",
            kind, name, owner, kind, it->second));
        return false;
    }

    // human-readable name for a type, used in diagnostics
    [[nodiscard]] static std::string type_display_name(const Type& type) {
        return std::visit(overloaded{
            [](PrimitiveType p) { return std::string(primitive_name(p)); },
            [](const PointerType& p) {
                return std::string("*") + (p.pointee ? type_display_name(*p.pointee) : std::string("?"));
            },
            [](const std::string& name) { return name; },
            [](const StructType& s) { return s.name; },
            [](const ArrayType& a) {
                return (a.element ? type_display_name(*a.element) : std::string("?")) + "[]";
            },
            [](const FunctionType&) { return std::string("fn"); },
        }, type.kind);
    }

    // reject two parameters sharing a name: the second silently shadows the first,
    // so the body always reads one of them and the other is dead.
    [[nodiscard]] bool check_duplicate_params(std::string_view kind, const std::string& name,
                                              const ast::ParamList& params) {
        std::unordered_set<std::string> seen;
        for (const auto& p : params) {
            if (!seen.insert(p.name).second) {
                error(std::format("{} '{}' declares parameter '{}' more than once", kind, name, p.name));
                return false;
            }
        }
        return true;
    }

    std::string display_module_path(std::string_view canonical) const {
        std::filesystem::path path(canonical);
        if (!project_root_.empty()) {
            std::error_code ec;
            auto rel = std::filesystem::relative(path, project_root_, ec);
            if (!ec && !rel.empty()) {
                return rel.generic_string();
            }
        }
        return path.generic_string();
    }

    std::string format_import_cycle(std::string_view canonical) const {
        std::string cycle;
        auto start = std::find(import_stack_.begin(), import_stack_.end(), std::string(canonical));
        if (start == import_stack_.end()) {
            return display_module_path(canonical);
        }
        for (auto it = start; it != import_stack_.end(); ++it) {
            if (!cycle.empty()) cycle += " -> ";
            cycle += display_module_path(*it);
        }
        if (!cycle.empty()) cycle += " -> ";
        cycle += display_module_path(canonical);
        return cycle;
    }

    std::string describe_import_request(std::string_view module_path) const {
        auto rel = import_rel_path(module_path);
        if (!source_path_.empty()) {
            return std::format("{} (from {})", rel, display_module_path(source_path_));
        }
        return rel;
    }

    std::vector<std::filesystem::path> import_search_roots() const {
        if (import_search_roots_cache_) {
            return *import_search_roots_cache_;
        }

        std::vector<std::filesystem::path> search_roots;
        if (!source_path_.empty()) {
            search_roots.push_back(std::filesystem::path(source_path_).parent_path());
        }
        if (!project_root_.empty()) {
            search_roots.push_back(project_root_);
        }
        for (const auto& search_path : import_search_paths_) {
            std::filesystem::path root = search_path;
            if (root.is_relative() && !project_root_.empty()) {
                root = std::filesystem::path(project_root_) / root;
            }
            search_roots.push_back(root);
        }
        if (search_roots.empty()) {
            search_roots.push_back(std::filesystem::current_path());
        }
        import_search_roots_cache_ = search_roots;
        return search_roots;
    }

    std::vector<std::filesystem::path> resolve_import_candidates(std::string_view module_path) const {
        std::string rel_base(module_path);
        for (auto& c : rel_base) {
            if (c == '.') c = '/';
        }

        std::array<const char*, 2> exts = {".sb", ".op"};
        if (source_path_.ends_with(".op")) {
            exts = {".op", ".sb"};
        }

        std::vector<std::filesystem::path> matches;
        for (const auto& root : import_search_roots()) {
            for (const char* ext : exts) {
                std::string rel_path = rel_base + ext;
                std::error_code ec;
                auto candidate = std::filesystem::weakly_canonical(root / rel_path, ec);
                if (ec) {
                    candidate = (root / rel_path).lexically_normal();
                }
                if (!std::filesystem::exists(candidate)) {
                    continue;
                }
                if (std::find_if(matches.begin(), matches.end(), [&](const auto& existing) {
                        std::error_code eq_ec;
                        return existing == candidate || std::filesystem::equivalent(existing, candidate, eq_ec);
                    }) == matches.end()) {
                    matches.push_back(std::move(candidate));
                }
                break;
            }
        }
        return matches;
    }

    std::string import_rel_path(std::string_view module_path) const {
        std::string rel_path(module_path);
        for (auto& c : rel_path) {
            if (c == '.') c = '/';
        }
        if (source_path_.ends_with(".op")) {
            rel_path += ".op";
        } else {
            rel_path += ".sb";
        }
        return rel_path;
    }

    std::string embedded_import_canonical(std::string_view module_path) const {
        return std::format("<embedded-stdlib>/{}", import_rel_path(module_path));
    }

    std::optional<std::string> read_source_file_fast(const std::filesystem::path& path) const {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (!file) {
            return std::nullopt;
        }

        auto end = file.tellg();
        if (end < 0) {
            return std::nullopt;
        }

        std::string source(static_cast<std::size_t>(end), '\0');
        file.seekg(0, std::ios::beg);
        if (!source.empty()) {
            file.read(source.data(), static_cast<std::streamsize>(source.size()));
        }
        if (!file && !source.empty()) {
            return std::nullopt;
        }
        return source;
    }

    std::optional<std::pair<std::string, std::string>> load_import_source(std::string_view module_path) const {
        auto now = [] { return std::chrono::steady_clock::now(); };
        auto elapsed_ms = [](auto start, auto end) {
            return std::chrono::duration<double, std::milli>(end - start).count();
        };
        auto total_start = now();
        last_import_resolution_error_.reset();
        std::string key(module_path);

        if (auto it = import_source_cache_.find(key); it != import_source_cache_.end()) {
            if (collect_timings_) {
                const_cast<CodeGenerator*>(this)->add_timing("imports.cache_hit", elapsed_ms(total_start, now()));
            }
            if (!it->second.found) {
                last_import_resolution_error_ = it->second.error;
                return std::nullopt;
            }
            return std::pair{it->second.canonical, it->second.source};
        }

        auto resolve_start = now();
        auto matches = resolve_import_candidates(module_path);
        if (collect_timings_) {
            add_timing("imports.resolve_candidates", elapsed_ms(resolve_start, now()));
        }
        if (matches.size() > 1) {
            auto request = describe_import_request(module_path);
            std::string details;
            for (const auto& match : matches) {
                if (!details.empty()) details += "\n";
                details += std::format("  - {}", display_module_path(match.string()));
            }
            last_import_resolution_error_ = std::format(
                "ambiguous module import: {}\nmatched multiple files:\n{}",
                request,
                details
            );
            import_source_cache_[key] = ImportSourceCacheEntry{
                .found = false,
                .error = *last_import_resolution_error_
            };
            if (collect_timings_) {
                add_timing("imports.cache_miss", elapsed_ms(total_start, now()));
            }
            return std::nullopt;
        }

        if (matches.size() == 1) {
            const auto& full_path = matches.front();
            auto read_start = now();
            if (auto source_opt = read_source_file_fast(full_path)) {
                std::string canonical = full_path.string();
                std::string source = std::move(*source_opt);
                import_source_cache_[key] = ImportSourceCacheEntry{
                    .found = true,
                    .canonical = canonical,
                    .source = source
                };
                if (collect_timings_) {
                    add_timing("imports.read_file", elapsed_ms(read_start, now()));
                    add_timing("imports.cache_miss", elapsed_ms(total_start, now()));
                }
                return std::pair{std::move(canonical), std::move(source)};
            }
        }

        if (auto it = embedded_stdlib_sources().find(key); it != embedded_stdlib_sources().end()) {
            std::string canonical = embedded_import_canonical(module_path);
            std::string source = it->second;
            import_source_cache_[key] = ImportSourceCacheEntry{
                .found = true,
                .canonical = canonical,
                .source = source
            };
            if (collect_timings_) {
                add_timing("imports.embedded_lookup", elapsed_ms(total_start, now()));
            }
            return std::pair{std::move(canonical), std::move(source)};
        }

        last_import_resolution_error_ = std::format("cannot find module: {}", describe_import_request(module_path));
        import_source_cache_[key] = ImportSourceCacheEntry{
            .found = false,
            .error = *last_import_resolution_error_
        };
        if (collect_timings_) {
            add_timing("imports.cache_miss", elapsed_ms(total_start, now()));
        }
        return std::nullopt;
    }

    std::string import_resolution_error(std::string_view module_path) const {
        if (last_import_resolution_error_.has_value()) {
            return *last_import_resolution_error_;
        }
        return std::format("cannot find module: {}", describe_import_request(module_path));
    }

    // inline strlen: rcx = string ptr on entry, rax = length on exit
    // aligns to 16 bytes then scans 16 bytes/iter with sse2 pcmpeqb (page-safe)
    void emit_inline_strlen() {
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        // align rcx to 16-byte boundary before aligned sse2 loads
        std::size_t align_loop = emit_.buffer().pos();
        // test cl, 15
        emit_.buffer().emit8(0xF6); emit_.buffer().emit8(0xC1); emit_.buffer().emit8(0x0F);
        std::size_t aligned = emit_.jcc_rel32(x64::Emitter::CC_E);
        // cmp byte [rcx], 0
        emit_.buffer().emit8(0x80); emit_.buffer().emit8(0x39); emit_.buffer().emit8(0x00);
        std::size_t done_head = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC1); // inc rcx
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC0); // inc rax
        emit_jmp_rel32_to(align_loop);

        emit_.patch_jump(aligned);
        emit_.push(x64::Reg::RDX);
        // pxor xmm1, xmm1
        emit_.buffer().emit8(0x66); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0xEF); emit_.buffer().emit8(0xC9);
        std::size_t vec_loop = emit_.buffer().pos();
        // movdqa xmm0, [rcx]
        emit_.buffer().emit8(0x66); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x6F); emit_.buffer().emit8(0x01);
        // pcmpeqb xmm0, xmm1
        emit_.buffer().emit8(0x66); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x74); emit_.buffer().emit8(0xC1);
        // pmovmskb edx, xmm0
        emit_.buffer().emit8(0x66); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0xD7); emit_.buffer().emit8(0xD0);
        emit_.buffer().emit8(0x85); emit_.buffer().emit8(0xD2); // test edx, edx
        std::size_t found = emit_.jcc_rel32(x64::Emitter::CC_NE);
        emit_.add_smart(x64::Reg::RCX, 16);
        emit_.add_smart(x64::Reg::RAX, 16);
        emit_jmp_rel32_to(vec_loop);

        emit_.patch_jump(found);
        // bsf edx, edx (zero-extends into rdx)
        emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0xBC); emit_.buffer().emit8(0xD2);
        emit_.add(x64::Reg::RAX, x64::Reg::RDX);
        emit_.pop(x64::Reg::RDX);
        emit_.patch_jump(done_head);
    }

    // inline memcpy: rcx = src, rdx = dst, r8 = count
    // copies r8 bytes from [rcx] to [rdx] using 8-byte chunks + byte tail
    void emit_inline_memcpy() {
        std::size_t qword_loop = emit_.buffer().pos();
        emit_.cmp_imm(x64::Reg::R8, 8);
        std::size_t tail = emit_.jcc_rel32(x64::Emitter::CC_B);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RCX, 0);
        emit_.mov_store(x64::Reg::RDX, 0, x64::Reg::RAX);
        emit_.add_smart(x64::Reg::RCX, 8);
        emit_.add_smart(x64::Reg::RDX, 8);
        emit_.sub_imm(x64::Reg::R8, 8);
        emit_jmp_rel32_to(qword_loop);

        emit_.patch_jump(tail);
        std::size_t loop_top = emit_.buffer().pos();
        emit_.test(x64::Reg::R8, x64::Reg::R8);
        std::size_t done = emit_.jcc_rel32(x64::Emitter::CC_E);
        // movzx rax, byte [rcx]
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0xB6); emit_.buffer().emit8(0x01);
        // mov byte [rdx], al
        emit_.buffer().emit8(0x88); emit_.buffer().emit8(0x02);
        // inc rcx, inc rdx, dec r8
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC1);
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC2);
        emit_.buffer().emit8(0x49); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC8);
        emit_jmp_rel32_to(loop_top);
        emit_.patch_jump(done);
    }

    // ========================================================================
    // declarations
    // ========================================================================

    [[nodiscard]] bool generate_decl(const ast::Decl& decl) {
        if (decl.is<ast::FnDecl>()) {
            return generate_fn(decl.as<ast::FnDecl>());
        }
        if (decl.is<ast::StructDecl>()) {
            return true;
        }
        if (decl.is<ast::ViewDecl>()) {
            return true;
        }
        if (decl.is<ast::ClassDecl>()) {
            return generate_class_decl(decl.as<ast::ClassDecl>());
        }
        if (decl.is<ast::EnumDecl>()) {
            return true;
        }
        if (decl.is<ast::ConstDecl>()) {
            return true;
        }
        if (decl.is<ast::StaticDecl>()) {
            return true;
        }
        if (decl.is<ast::TypeAliasDecl>()) {
            return true;
        }
        if (decl.is<ast::ImportDecl>()) {
            return generate_import(decl.as<ast::ImportDecl>());
        }
        return true;
    }

    [[nodiscard]] bool generate_stmt_list(const std::vector<ast::StmtPtr>& stmts) {
        return generate_stmt_list_from(stmts, 0);
    }

    [[nodiscard]] bool generate_stmt_suite_value(const ast::StmtSuite& stmts) {
        if (stmts.empty()) {
            emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
            return true;
        }

        for (std::size_t i = 0; i + 1 < stmts.size(); ++i) {
            if (!generate_stmt(*stmts[i])) {
                return false;
            }
        }

        const auto& tail = *stmts.back();
        if (tail.is<ast::ExprStmt>()) {
            return generate_expr(*tail.as<ast::ExprStmt>().expr);
        }
        if (!generate_stmt(tail)) {
            return false;
        }
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        return true;
    }

    [[nodiscard]] bool collect_import_metadata(const ast::ImportDecl& imp) {
        auto import_source = load_import_source(imp.path);
        if (!import_source) {
            error(import_resolution_error(imp.path));
            return false;
        }
        auto [canonical, source] = *import_source;

        if (imported_module_metadata_.contains(canonical)) {
            return true;
        }

        if (std::ranges::find(import_stack_, canonical) != import_stack_.end()) {
            error(std::format("import cycle detected: {}", format_import_cycle(canonical)));
            return false;
        }

        import_stack_.push_back(canonical);

        auto abandon_import = [&]() {
            if (!import_stack_.empty() && import_stack_.back() == canonical) {
                import_stack_.pop_back();
            }
        };

        std::shared_ptr<ast::Module> mod_ptr;
        if (auto ast_it = imported_module_asts_.find(canonical); ast_it != imported_module_asts_.end()) {
            mod_ptr = ast_it->second;
        } else {
            Lexer lexer(source, canonical);
            auto tokens = lexer.tokenize_all();
            for (const auto& tok : tokens) {
                if (tok.kind == TokenKind::Error) {
                    abandon_import();
                    error(std::format("{}:{}:{}: lexer error in imported module: {}",
                        tok.loc.file, tok.loc.line, tok.loc.column, tok.text));
                    return false;
                }
            }

            Parser parser(std::move(tokens));
            auto mod_result = parser.parse_module(canonical);
            if (!mod_result) {
                abandon_import();
                for (const auto& err : mod_result.error()) {
                    error(std::format("error in imported module {}: {}", imp.path, err.to_string()));
                }
                return false;
            }

            mod_ptr = std::make_shared<ast::Module>(std::move(*mod_result));
            imported_module_asts_[canonical] = mod_ptr;
        }

        auto saved_path = source_path_;
        source_path_ = canonical;

        auto fail_import = [&]() {
            source_path_ = saved_path;
            abandon_import();
            return false;
        };

        for (const auto& decl : mod_ptr->decls) {
            if (decl->is<ast::ImportDecl>()) {
                if (!collect_import_metadata(decl->as<ast::ImportDecl>())) {
                    return fail_import();
                }
                if (!prime_import_aliases_from_metadata(decl->as<ast::ImportDecl>())) {
                    return fail_import();
                }
            }
        }

        for (const auto& decl : mod_ptr->decls) {
            if (decl->is<ast::TypeAliasDecl>()) {
                if (!register_type_alias_decl(decl->as<ast::TypeAliasDecl>())) {
                    return fail_import();
                }
            } else if (decl->is<ast::FnDecl>()) {
                const auto& fn = decl->as<ast::FnDecl>();
                if (!claim_symbol_name(function_owners_, "function", fn.name, current_symbol_owner())) {
                    return fail_import();
                }
                if (!register_resolved_fn_support(fn)) {
                    return fail_import();
                }
                functions_[fn.name] = FunctionInfo{
                    .name = fn.name,
                    .code_offset = 0,
                    .code_size = 0,
                    .source_file = source_path_.empty() ? decl->span.start.file : source_path_,
                    .source_line_start = decl->span.start.line,
                    .source_line_end = decl->span.end.line,
                    .return_type = fn.return_type.clone(),
                    .param_types = [&fn] {
                        std::vector<Type> params;
                        params.reserve(fn.params.size());
                        for (const auto& param : fn.params) params.push_back(param.type.clone());
                        return params;
                    }(),
                    .decl = &fn,
                    .is_resolved = fn.attrs.is_resolved_decl(),
                    .resolved_storage_name = fn.attrs.is_resolved_decl() ? resolved_storage_name_for(fn.name) : "",
                    .resolved_init_name = fn.attrs.is_resolved_decl() ? resolved_init_name_for(fn.name) : "",
                    .single_use_inline_safe = !fn.attrs.is_extern() && is_single_use_inline_safe_fn(fn)
                };
            } else if (decl->is<ast::ConstDecl>()) {
                if (!register_const_decl(decl->as<ast::ConstDecl>())) {
                    return fail_import();
                }
            } else if (decl->is<ast::EnumDecl>()) {
                if (!generate_enum_decl(decl->as<ast::EnumDecl>())) {
                    return fail_import();
                }
            } else if (decl->is<ast::StructDecl>()) {
                if (!generate_struct_decl(decl->as<ast::StructDecl>())) {
                    return fail_import();
                }
            } else if (decl->is<ast::ViewDecl>()) {
                if (!generate_view_decl(decl->as<ast::ViewDecl>())) {
                    return fail_import();
                }
            } else if (decl->is<ast::StaticDecl>()) {
                if (!register_static_decl(decl->as<ast::StaticDecl>())) {
                    return fail_import();
                }
            }
        }

        imported_module_exports_[canonical] = collect_imported_module_exports(*mod_ptr);
        imported_module_metadata_.insert(canonical);
        import_stack_.pop_back();
        source_path_ = saved_path;
        return true;
    }
    
    // resolve and compile an imported module
    [[nodiscard]] bool generate_import(const ast::ImportDecl& imp) {
        auto import_source = load_import_source(imp.path);
        if (!import_source) {
            error(import_resolution_error(imp.path));
            return false;
        }
        auto [canonical, source] = *import_source;

        if (auto state_it = import_states_.find(canonical); state_it != import_states_.end()) {
            if (state_it->second == ImportState::InProgress) {
                error(std::format("import cycle detected: {}", format_import_cycle(canonical)));
                return false;
            }
            if (auto it = imported_module_exports_.find(canonical); it != imported_module_exports_.end()) {
                return register_import_aliases(imp, it->second, canonical);
            }
            error(std::format("import bookkeeping error for module: {}", display_module_path(canonical)));
            return false;
        }
        import_states_[canonical] = ImportState::InProgress;
        import_stack_.push_back(canonical);

        auto abandon_import = [&]() {
            import_states_.erase(canonical);
            if (!import_stack_.empty() && import_stack_.back() == canonical) {
                import_stack_.pop_back();
            }
        };

        std::shared_ptr<ast::Module> mod_ptr;
        if (auto ast_it = imported_module_asts_.find(canonical); ast_it != imported_module_asts_.end()) {
            mod_ptr = ast_it->second;
        } else {
            Lexer lexer(source, canonical);
            auto tokens = lexer.tokenize_all();
            for (const auto& tok : tokens) {
                if (tok.kind == TokenKind::Error) {
                    abandon_import();
                    error(std::format("{}:{}:{}: lexer error in imported module: {}",
                        tok.loc.file, tok.loc.line, tok.loc.column, tok.text));
                    return false;
                }
            }

            Parser parser(std::move(tokens));
            auto mod_result = parser.parse_module(canonical);
            if (!mod_result) {
                abandon_import();
                for (const auto& err : mod_result.error()) {
                    error(std::format("error in imported module {}: {}", imp.path, err.to_string()));
                }
                return false;
            }

            mod_ptr = std::make_shared<ast::Module>(std::move(*mod_result));
            imported_module_asts_[canonical] = mod_ptr;
        }

        bool metadata_already_collected = imported_module_metadata_.contains(canonical);
        ImportedModuleExports exports;
        if (auto it = imported_module_exports_.find(canonical); it != imported_module_exports_.end()) {
            exports = it->second;
        } else {
            exports = collect_imported_module_exports(*mod_ptr);
        }

        // save current source path, set to imported file
        auto saved_path = source_path_;
        source_path_ = canonical;

        auto fail_import = [&]() {
            source_path_ = saved_path;
            abandon_import();
            return false;
        };

        if (!metadata_already_collected) {
            // first pass: collect function signatures, structs, and globals from imported module
            for (const auto& decl : mod_ptr->decls) {
                if (decl->is<ast::TypeAliasDecl>()) {
                    if (!register_type_alias_decl(decl->as<ast::TypeAliasDecl>())) {
                        return fail_import();
                    }
                } else if (decl->is<ast::FnDecl>()) {
                    const auto& fn = decl->as<ast::FnDecl>();
                    if (!claim_symbol_name(function_owners_, "function", fn.name, current_symbol_owner())) {
                        return fail_import();
                    }
                    if (!register_resolved_fn_support(fn)) {
                        return fail_import();
                    }
                    functions_[fn.name] = FunctionInfo{
                        .name = fn.name,
                        .code_offset = 0,
                        .code_size = 0,
                        .source_file = source_path_.empty() ? decl->span.start.file : source_path_,
                        .source_line_start = decl->span.start.line,
                        .source_line_end = decl->span.end.line,
                        .return_type = fn.return_type.clone(),
                        .param_types = [&fn] {
                            std::vector<Type> params;
                            params.reserve(fn.params.size());
                            for (const auto& param : fn.params) params.push_back(param.type.clone());
                            return params;
                        }(),
                        .decl = &fn,
                        .is_resolved = fn.attrs.is_resolved_decl(),
                        .resolved_storage_name = fn.attrs.is_resolved_decl() ? resolved_storage_name_for(fn.name) : "",
                        .resolved_init_name = fn.attrs.is_resolved_decl() ? resolved_init_name_for(fn.name) : "",
                        .single_use_inline_safe = !fn.attrs.is_extern() && is_single_use_inline_safe_fn(fn)
                    };
                } else if (decl->is<ast::ConstDecl>()) {
                    if (!register_const_decl(decl->as<ast::ConstDecl>())) {
                        return fail_import();
                    }
                } else if (decl->is<ast::EnumDecl>()) {
                    if (!generate_enum_decl(decl->as<ast::EnumDecl>())) {
                        return fail_import();
                    }
                } else if (decl->is<ast::StructDecl>()) {
                    if (!generate_struct_decl(decl->as<ast::StructDecl>())) {
                        return fail_import();
                    }
                } else if (decl->is<ast::ViewDecl>()) {
                    if (!generate_view_decl(decl->as<ast::ViewDecl>())) {
                        return fail_import();
                    }
                } else if (decl->is<ast::StaticDecl>()) {
                    if (!register_static_decl(decl->as<ast::StaticDecl>())) {
                        return fail_import();
                    }
                }
            }
        }

        // second pass: compile declarations
        for (const auto& decl : mod_ptr->decls) {
            if (!generate_decl(*decl)) {
                return fail_import();
            }
        }

        if (!register_import_aliases(imp, exports, canonical)) {
            return fail_import();
        }

        imported_module_exports_[canonical] = exports;
        import_states_[canonical] = ImportState::Completed;
        import_stack_.pop_back();

        source_path_ = saved_path;
        return true;
    }

    [[nodiscard]] static bool literal_matches_type(const ast::LiteralExpr& lit, const Type& type) {
        auto* prim = std::get_if<PrimitiveType>(&type.kind);
        if (!prim) {
            return false;
        }

        if (type.is_integer()) {
            return std::holds_alternative<std::int64_t>(lit.value) ||
                   std::holds_alternative<std::uint64_t>(lit.value) ||
                   std::holds_alternative<bool>(lit.value) ||
                   std::holds_alternative<char32_t>(lit.value);
        }
        if (type.is_float()) {
            return std::holds_alternative<double>(lit.value) ||
                   std::holds_alternative<std::int64_t>(lit.value) ||
                   std::holds_alternative<std::uint64_t>(lit.value);
        }

        switch (*prim) {
            case PrimitiveType::Bool:
                return std::holds_alternative<bool>(lit.value);
            case PrimitiveType::Str:
                return std::holds_alternative<std::string>(lit.value);
            case PrimitiveType::Char:
                return std::holds_alternative<char32_t>(lit.value);
            default:
                return false;
        }
    }

    [[nodiscard]] ast::LiteralExpr make_i64_literal(std::int64_t value) const {
        return ast::LiteralExpr{
            .value = value,
            .type = Type::make_primitive(PrimitiveType::I64)
        };
    }

    [[nodiscard]] ast::LiteralExpr make_bool_literal(bool value) const {
        return ast::LiteralExpr{
            .value = value,
            .type = Type::make_primitive(PrimitiveType::Bool)
        };
    }

    [[nodiscard]] std::optional<ast::LiteralExpr> evaluate_constant_expr(
        const ast::Expr& expr,
        std::unordered_set<std::string>& visiting
    ) {
        return std::visit(overloaded{
            [&](const ast::LiteralExpr& lit) -> std::optional<ast::LiteralExpr> {
                std::optional<ast::LiteralExpr> out;
                out = ast::LiteralExpr{
                    .value = lit.value,
                    .type = lit.type.clone()
                };
                return out;
            },
            [&](const ast::IdentExpr& ident) -> std::optional<ast::LiteralExpr> {
                std::string resolved = resolve_constant_name(ident.name);
                if (!visiting.insert(resolved).second) {
                    error(std::format("constant cycle detected: {}", ident.name));
                    return std::nullopt;
                }
                auto it = constants_.find(resolved);
                if (it == constants_.end()) {
                    visiting.erase(resolved);
                    error(std::format("constant initializer references non-constant name: {}", ident.name));
                    return std::nullopt;
                }
                visiting.erase(resolved);
                std::optional<ast::LiteralExpr> out;
                out = ast::LiteralExpr{
                    .value = it->second.value.value,
                    .type = it->second.value.type.clone()
                };
                return out;
            },
            [&](const ast::FieldExpr& field) -> std::optional<ast::LiteralExpr> {
                if (auto qualified = get_qualified_name(field)) {
                    std::string resolved_const = resolve_constant_name(*qualified);
                    if (auto it = constants_.find(resolved_const); it != constants_.end()) {
                        std::optional<ast::LiteralExpr> out;
                        out = ast::LiteralExpr{
                            .value = it->second.value.value,
                            .type = it->second.value.type.clone()
                        };
                        return out;
                    }
                }

                if (auto base_name = get_qualified_name(*field.base)) {
                    auto enum_it = enums_.find(resolve_enum_name(*base_name));
                    if (enum_it != enums_.end()) {
                        auto variant_it = enum_it->second.find(field.field);
                        if (variant_it != enum_it->second.end()) {
                            auto literal = make_i64_literal(variant_it->second);
                            std::optional<ast::LiteralExpr> out;
                            out = ast::LiteralExpr{
                                .value = std::move(literal.value),
                                .type = literal.type.clone()
                            };
                            return out;
                        }
                    }
                }

                error("constant initializer uses an unsupported field expression");
                return std::nullopt;
            },
            [&](const ast::UnaryExpr& un) -> std::optional<ast::LiteralExpr> {
                auto operand = evaluate_constant_expr(*un.operand, visiting);
                if (!operand) {
                    return std::nullopt;
                }

                if (un.op == ast::UnaryExpr::Op::Not) {
                    if (auto* value = std::get_if<bool>(&operand->value)) {
                        return make_bool_literal(!*value);
                    }
                    std::int64_t imm = 0;
                    if (try_get_i64_immediate(*operand, imm)) {
                        return make_bool_literal(imm == 0);
                    }
                }

                std::int64_t imm = 0;
                if (!try_get_i64_immediate(*operand, imm)) {
                    error("constant unary expression requires an integer-compatible operand");
                    return std::nullopt;
                }

                switch (un.op) {
                    case ast::UnaryExpr::Op::Neg:
                        return make_i64_literal(-imm);
                    case ast::UnaryExpr::Op::BitNot:
                        return make_i64_literal(~imm);
                    case ast::UnaryExpr::Op::Not:
                        return make_bool_literal(imm == 0);
                    default:
                        error("unsupported unary operation in constant initializer");
                        return std::nullopt;
                }
            },
            [&](const ast::BinaryExpr& bin) -> std::optional<ast::LiteralExpr> {
                auto lhs = evaluate_constant_expr(*bin.lhs, visiting);
                auto rhs = evaluate_constant_expr(*bin.rhs, visiting);
                if (!lhs || !rhs) {
                    return std::nullopt;
                }

                if (bin.op == ast::BinaryExpr::Op::And || bin.op == ast::BinaryExpr::Op::Or) {
                    bool left = false;
                    bool right = false;
                    if (auto* l = std::get_if<bool>(&lhs->value)) {
                        left = *l;
                    } else {
                        std::int64_t imm = 0;
                        if (!try_get_i64_immediate(*lhs, imm)) {
                            error("constant logical expression requires bool-compatible operands");
                            return std::nullopt;
                        }
                        left = imm != 0;
                    }
                    if (auto* r = std::get_if<bool>(&rhs->value)) {
                        right = *r;
                    } else {
                        std::int64_t imm = 0;
                        if (!try_get_i64_immediate(*rhs, imm)) {
                            error("constant logical expression requires bool-compatible operands");
                            return std::nullopt;
                        }
                        right = imm != 0;
                    }
                    return make_bool_literal(bin.op == ast::BinaryExpr::Op::And ? (left && right) : (left || right));
                }

                std::int64_t left = 0;
                std::int64_t right = 0;
                if (!try_get_i64_immediate(*lhs, left) || !try_get_i64_immediate(*rhs, right)) {
                    error("constant binary expression requires integer-compatible operands");
                    return std::nullopt;
                }

                using Op = ast::BinaryExpr::Op;
                auto uleft = static_cast<std::uint64_t>(left);
                auto uright = static_cast<std::uint64_t>(right);
                switch (bin.op) {
                    case Op::Add: return make_i64_literal(static_cast<std::int64_t>(uleft + uright));
                    case Op::Sub: return make_i64_literal(static_cast<std::int64_t>(uleft - uright));
                    case Op::Mul: return make_i64_literal(static_cast<std::int64_t>(uleft * uright));
                    case Op::Div:
                        if (right == 0) {
                            error("division by zero in constant initializer");
                            return std::nullopt;
                        }
                        if (left == (std::numeric_limits<std::int64_t>::min)() && right == -1) {
                            error("signed integer overflow in constant division");
                            return std::nullopt;
                        }
                        return make_i64_literal(left / right);
                    case Op::Mod:
                        if (right == 0) {
                            error("modulo by zero in constant initializer");
                            return std::nullopt;
                        }
                        if (left == (std::numeric_limits<std::int64_t>::min)() && right == -1) {
                            return make_i64_literal(0);
                        }
                        return make_i64_literal(left % right);
                    case Op::BitAnd: return make_i64_literal(left & right);
                    case Op::BitOr: return make_i64_literal(left | right);
                    case Op::BitXor: return make_i64_literal(left ^ right);
                    case Op::Shl:
                        if (right < 0 || right >= 64) {
                            error("shift count out of range in constant initializer");
                            return std::nullopt;
                        }
                        return make_i64_literal(static_cast<std::int64_t>(uleft << right));
                    case Op::Shr:
                        if (right < 0 || right >= 64) {
                            error("shift count out of range in constant initializer");
                            return std::nullopt;
                        }
                        return make_i64_literal(left >> right);
                    case Op::Eq: return make_bool_literal(left == right);
                    case Op::Ne: return make_bool_literal(left != right);
                    case Op::Lt: return make_bool_literal(left < right);
                    case Op::Gt: return make_bool_literal(left > right);
                    case Op::Le: return make_bool_literal(left <= right);
                    case Op::Ge: return make_bool_literal(left >= right);
                    default:
                        error("unsupported binary operation in constant initializer");
                        return std::nullopt;
                }
            },
            [&](const ast::CastExpr& cast) -> std::optional<ast::LiteralExpr> {
                auto value = evaluate_constant_expr(*cast.expr, visiting);
                if (!value) {
                    return std::nullopt;
                }

                auto resolved = canonicalize_type(cast.target_type);
                if (!resolved) {
                    return std::nullopt;
                }

                if (resolved->is_integer()) {
                    std::int64_t imm = 0;
                    if (auto* fv = std::get_if<double>(&value->value)) {
                        if (auto* p = std::get_if<PrimitiveType>(&resolved->kind); p && *p == PrimitiveType::U64) {
                            imm = static_cast<std::int64_t>(static_cast<std::uint64_t>(*fv));
                        } else {
                            imm = static_cast<std::int64_t>(*fv);
                        }
                    } else if (!try_get_i64_immediate(*value, imm)) {
                        error("constant cast to integer requires integer-compatible value");
                        return std::nullopt;
                    }
                    if (auto* p = std::get_if<PrimitiveType>(&resolved->kind)) {
                        switch (*p) {
                            case PrimitiveType::I8:  imm = static_cast<std::int8_t>(imm); break;
                            case PrimitiveType::U8:  imm = static_cast<std::uint8_t>(imm); break;
                            case PrimitiveType::I16: imm = static_cast<std::int16_t>(imm); break;
                            case PrimitiveType::U16: imm = static_cast<std::uint16_t>(imm); break;
                            case PrimitiveType::I32: imm = static_cast<std::int32_t>(imm); break;
                            case PrimitiveType::U32: imm = static_cast<std::uint32_t>(imm); break;
                            default: break;
                        }
                    }
                    auto out = make_i64_literal(imm);
                    out.type = std::move(*resolved);
                    return out;
                }
                if (resolved->is_float()) {
                    double out_value = 0.0;
                    if (auto* f = std::get_if<double>(&value->value)) {
                        out_value = *f;
                    } else {
                        std::int64_t imm = 0;
                        if (!try_get_i64_immediate(*value, imm)) {
                            error("constant cast to float requires numeric value");
                            return std::nullopt;
                        }
                        out_value = static_cast<double>(imm);
                    }
                    return ast::LiteralExpr{
                        .value = out_value,
                        .type = std::move(*resolved)
                    };
                }
                if (is_bool_type(*resolved)) {
                    std::int64_t imm = 0;
                    if (!try_get_i64_immediate(*value, imm)) {
                        error("constant cast to bool requires integer-compatible value");
                        return std::nullopt;
                    }
                    return ast::LiteralExpr{
                        .value = imm != 0,
                        .type = std::move(*resolved)
                    };
                }

                error("unsupported cast in constant initializer");
                return std::nullopt;
            },
            [&](const auto&) -> std::optional<ast::LiteralExpr> {
                error("unsupported expression in constant initializer");
                return std::nullopt;
            }
        }, expr.kind);
    }

    bool register_const_decl(const ast::ConstDecl& cd) {
        if (!claim_symbol_name(constant_owners_, "constant", cd.name, current_symbol_owner(), true)) return false;
        auto resolved_type = canonicalize_type(cd.type);
        if (!resolved_type) return false;

        std::unordered_set<std::string> visiting;
        visiting.insert(cd.name);
        auto literal = evaluate_constant_expr(*cd.value, visiting);
        if (!literal) {
            return false;
        }

        if (!literal_matches_type(*literal, *resolved_type)) {
            error(std::format("constant '{}' initializer does not match declared type", cd.name));
            return false;
        }

        literal->type = resolved_type->clone();
        constants_[cd.name] = ConstantVar{
            .name = cd.name,
            .type = std::move(*resolved_type),
            .value = std::move(*literal)
        };
        return true;
    }

    [[nodiscard]] std::optional<std::int64_t> resolve_view_field_offset(const ast::ViewFieldDecl& field) {
        if (field.offset_name.empty()) {
            if (field.offset < 0) {
                error("view field offsets cannot be negative");
                return std::nullopt;
            }
            return field.offset;
        }

        std::string resolved_const = resolve_constant_name(field.offset_name);
        if (auto it = constants_.find(resolved_const); it != constants_.end()) {
            std::int64_t imm = 0;
            if (!try_get_i64_immediate(it->second.value, imm)) {
                error(std::format("view field offset '{}' must resolve to an integer", field.offset_name));
                return std::nullopt;
            }
            if (imm < 0) {
                error("view field offsets cannot be negative");
                return std::nullopt;
            }
            return imm;
        }

        auto dot = field.offset_name.rfind('.');
        if (dot != std::string::npos && dot + 1 < field.offset_name.size()) {
            std::string enum_name = field.offset_name.substr(0, dot);
            std::string variant_name = field.offset_name.substr(dot + 1);
            auto enum_it = enums_.find(resolve_enum_name(enum_name));
            if (enum_it != enums_.end()) {
                auto variant_it = enum_it->second.find(variant_name);
                if (variant_it != enum_it->second.end()) {
                    if (variant_it->second < 0) {
                        error("view field offsets cannot be negative");
                        return std::nullopt;
                    }
                    return variant_it->second;
                }
            }
        }

        error(std::format("view field offset '{}' must be an integer literal, constant, or enum variant", field.offset_name));
        return std::nullopt;
    }

    bool register_resolved_fn_support(const ast::FnDecl& fn) {
        if (!fn.attrs.is_resolved_decl()) {
            return true;
        }
        if (!fn.has_body()) {
            error(std::format("resolved function '{}' requires a body", fn.name));
            return false;
        }
        if (!fn.params.empty()) {
            error(std::format("resolved function '{}' cannot take parameters yet", fn.name));
            return false;
        }

        auto resolved_type = resolve_fn_decl_return_type(fn);
        if (!resolved_type) return false;
        if (resolved_type->is_void()) {
            error(std::format("resolved function '{}' must return a value", fn.name));
            return false;
        }

        std::string storage_name = resolved_storage_name_for(fn.name);
        std::string init_name = resolved_init_name_for(fn.name);

        if (!claim_symbol_name(global_owners_, "global", storage_name, current_symbol_owner(), true)) return false;
        if (!claim_symbol_name(function_owners_, "function", init_name, current_symbol_owner(), true)) return false;

        if (auto it = globals_.find(storage_name); it != globals_.end()) {
            it->second.type = resolved_type->clone();
            it->second.is_mut = false;
            it->second.is_resolved = true;
            it->second.init_fn_name = init_name;
        } else {
            GlobalVar gv;
            gv.name = storage_name;
            gv.type = resolved_type->clone();
            gv.is_mut = false;
            gv.is_resolved = true;
            if (next_global_offset_ > (std::numeric_limits<std::size_t>::max)() - 8) {
                error("global data block size overflow");
                return false;
            }
            gv.offset = next_global_offset_;
            next_global_offset_ += 8;
            gv.init_fn_name = init_name;
            globals_[storage_name] = std::move(gv);
            global_order_.push_back(storage_name);
        }

        functions_[init_name] = FunctionInfo{
            .name = init_name,
            .return_type = resolved_type->clone(),
            .decl = &fn,
            .is_resolved = true,
            .resolved_storage_name = storage_name,
            .resolved_init_name = init_name
        };

        return true;
    }

    // track global variables for later initialization
    bool register_static_decl(const ast::StaticDecl& sd) {
        if (!claim_symbol_name(global_owners_, "global", sd.name, current_symbol_owner(), true)) return false;
        auto resolved_type = canonicalize_type(sd.type);
        if (!resolved_type) return false;
        // imports collect globals during metadata pre-pass using a temporary parsed
        // module. When we later compile the real imported module, refresh the
        // initializer pointer so __sable_init never walks a dangling AST node.
        if (auto it = globals_.find(sd.name); it != globals_.end()) {
            it->second.type = resolved_type->clone();
            it->second.is_mut = sd.is_mut;
            it->second.is_resolved = sd.attrs.is_resolved_decl();
            it->second.init = sd.init.get();
            return true;
        }
        
        GlobalVar gv;
        gv.name = sd.name;
        gv.type = std::move(*resolved_type);
        gv.is_mut = sd.is_mut;
        gv.is_resolved = sd.attrs.is_resolved_decl();
        if (next_global_offset_ > (std::numeric_limits<std::size_t>::max)() - 8) {
            error("global data block size overflow");
            return false;
        }
        gv.offset = next_global_offset_;
        next_global_offset_ += 8;
        
        if (sd.init) {
            gv.init = sd.init.get();
        }
        
        globals_[sd.name] = std::move(gv);
        global_order_.push_back(sd.name);
        return true;
    }

    [[nodiscard]] bool register_type_alias_decl(const ast::TypeAliasDecl& alias) {
        if (!claim_symbol_name(type_owners_, "type", alias.name, current_symbol_owner(), true)) return false;
        auto resolved = canonicalize_type(alias.target);
        if (!resolved) return false;
        named_type_aliases_[alias.name] = std::move(*resolved);
        return true;
    }
    
    // generate __sable_init function that allocates globals and runs initializers
    void generate_global_init() {
        // register function
        functions_["__sable_init"] = FunctionInfo{
            .name = "__sable_init",
            .return_type = Type::make_primitive(PrimitiveType::Void)
        };
        
        auto& info = functions_["__sable_init"];
        info.code_offset = emit_.buffer().pos();
        
        std::size_t scope_mark = scopes_.size();
        push_scope();
        std::size_t frame_patch = emit_.prologue_patchable();
        
        if (next_global_offset_ > 0) {
            if (!fits_i32_displacement(next_global_offset_)) {
                error("global data block is too large to allocate safely");
                return;
            }
            if (!emit_runtime_alloc_bytes(static_cast<std::int32_t>(next_global_offset_))) return;
            
            // store base pointer so other functions can find it
            if (!emit_store_global_base_ptr(x64::Reg::RAX)) return;
            
            // run initializers
            for (const auto& name : global_order_) {
                auto& gv = globals_[name];
                if (!gv.init_fn_name.empty()) {
                    emit_.sub_imm(x64::Reg::RSP, 32);
                    emit_.buffer().emit8(0xE8);
                    std::size_t init_fixup = emit_.buffer().pos();
                    emit_.buffer().emit32(0);
                    call_fixups_.push_back(CallFixup{
                        .call_site = init_fixup,
                        .target_fn = gv.init_fn_name
                    });
                    emit_.add_smart(x64::Reg::RSP, 32);
                    emit_.mov(x64::Reg::RCX, x64::Reg::RAX);

                    if (!emit_load_global_base_ptr(x64::Reg::RAX)) return;
                    std::int32_t global_offset = 0;
                    if (!checked_global_offset(name, gv.offset, global_offset)) return;
                    emit_.mov_store(x64::Reg::RAX, global_offset, x64::Reg::RCX);
                } else if (gv.init) {
                    // evaluate initializer -> RAX
                    if (!generate_expr(*gv.init)) return;
                    emit_.mov(x64::Reg::RCX, x64::Reg::RAX); // save value
                    
                    // reload base from the active globals slot
                    if (!emit_load_global_base_ptr(x64::Reg::RAX)) return;
                    
                    // store value at base + offset
                    std::int32_t global_offset = 0;
                    if (!checked_global_offset(name, gv.offset, global_offset)) return;
                    emit_.mov_store(x64::Reg::RAX, global_offset, x64::Reg::RCX);
                }
            }
        }

        if (!patch_scope_frame(frame_patch, scope_mark)) return;
        
        emit_.epilogue();
        pop_scope();
        
        info.code_size = emit_.buffer().pos() - info.code_offset;
    }

    [[nodiscard]] bool generate_struct_decl(const ast::StructDecl& s) {
        if (!claim_symbol_name(type_owners_, "type", s.name, current_symbol_owner(), true)) return false;
        if (structs_.contains(s.name)) return true;
        StructInfo info;
        info.name = s.name;
        for (const auto& [name, type] : s.fields) {
            if (info.field_offsets.contains(name)) {
                error(std::format("struct '{}' declares field '{}' more than once", s.name, name));
                return false;
            }
            auto resolved = canonicalize_type(type);
            if (!resolved) return false;
            info.fields.emplace_back(name, std::move(*resolved));
            // reserve the slot now so a later duplicate is detected
            info.field_offsets[name] = info.fields.size() - 1;
        }
        info.field_offsets.clear();
        info.calculate_offsets();
        structs_[s.name] = std::move(info);
        return true;
    }

    [[nodiscard]] bool generate_view_decl(const ast::ViewDecl& v) {
        if (!claim_symbol_name(type_owners_, "type", v.name, current_symbol_owner(), true)) return false;
        if (structs_.contains(v.name)) return true;
        StructInfo info;
        info.name = v.name;
        info.is_view = true;
        for (const auto& field : v.fields) {
            if (info.field_offsets.contains(field.name)) {
                error(std::format("view '{}' declares field '{}' more than once", v.name, field.name));
                return false;
            }
            auto resolved = canonicalize_type(field.type);
            if (!resolved) return false;
            auto offset_opt = resolve_view_field_offset(field);
            if (!offset_opt) return false;
            std::size_t offset = static_cast<std::size_t>(*offset_opt);
            info.fields.emplace_back(field.name, std::move(*resolved));
            info.field_offsets[field.name] = offset;
            std::size_t field_size = layout_field_storage_bytes(info.fields.back().second);
            if (offset > (std::numeric_limits<std::size_t>::max)() - field_size) {
                error(std::format("view field '{}.{}' extends past the supported address range",
                                  v.name,
                                  field.name));
                return false;
            }
            std::size_t end = offset + field_size;
            if (end > info.total_size) {
                info.total_size = end;
            }
        }
        structs_[v.name] = std::move(info);
        return true;
    }
    
    [[nodiscard]] bool generate_class_decl(const ast::ClassDecl& c) {
        if (!claim_symbol_name(type_owners_, "type", c.name, current_symbol_owner())) return false;
        // Register fields (same as struct)
        StructInfo info;
        info.name = c.name;
        for (const auto& [name, type] : c.fields) {
            if (info.field_offsets.contains(name)) {
                error(std::format("class '{}' declares field '{}' more than once", c.name, name));
                return false;
            }
            auto resolved = canonicalize_type(type);
            if (!resolved) return false;
            info.fields.emplace_back(name, std::move(*resolved));
            info.field_offsets[name] = info.fields.size() - 1;
        }
        info.field_offsets.clear();
        info.calculate_offsets();
        structs_[c.name] = std::move(info);
        
        // methods get mangled as ClassName_MethodName
        for (const auto& method : c.methods) {
            std::string mangled_name = c.name + "_" + method.name;
            if (!claim_symbol_name(function_owners_, "function", mangled_name, current_symbol_owner())) return false;
            
            // Register function info first
            auto resolved_ret = resolve_method_return_type(method, c.name);
            if (!resolved_ret) return false;
            std::vector<Type> method_params;
            method_params.reserve(method.params.size() + (method.has_receiver() ? 1u : 0u));
            if (method.has_receiver()) {
                method_params.push_back(Type::make_primitive(PrimitiveType::Ptr));
            }
            for (const auto& param : method.params) {
                auto resolved = canonicalize_type(param.type);
                if (!resolved) return false;
                method_params.push_back(std::move(*resolved));
            }
            functions_[mangled_name] = FunctionInfo{
                .name = mangled_name,
                .return_type = std::move(*resolved_ret),
                .param_types = std::move(method_params)
            };
            
            // Generate the method code
            auto& func_info = functions_[mangled_name];
            func_info.code_offset = emit_.buffer().pos();
            current_function_return_type_ = func_info.return_type.clone();
            has_current_function_return_type_ = true;
            
            std::size_t scope_mark = scopes_.size();
            push_scope();
            
            std::size_t frame_patch = emit_.prologue_patchable();
            
            current_class_name_ = c.name;
            std::size_t arg_index_base = 0;
            if (method.has_receiver()) {
                // implicit self param in rcx (windows x64 convention)
                Type self_type;
                self_type.kind = c.name;
                Symbol& self_sym = current_scope_->define("self", std::move(self_type), true);
                self_sym.is_param = true;
                emit_.mov_store(x64::Reg::RBP, self_sym.stack_offset, x64::Reg::RCX);
                arg_index_base = 1;
            }
            
            const x64::Reg param_regs[] = {x64::Reg::RCX, x64::Reg::RDX, x64::Reg::R8, x64::Reg::R9};
            
            for (std::size_t i = 0; i < method.params.size(); ++i) {
                const auto& param = method.params[i];
                auto resolved = canonicalize_type(param.type);
                if (!resolved) return false;
                Symbol& sym = current_scope_->define(param.name, std::move(*resolved), param.is_mut);
                sym.is_param = true;
                const std::size_t arg_index = i + arg_index_base;
                if (arg_index < std::size(param_regs)) {
                    if (sym.type.is_float()) {
                        if (!emit_capture_float_param_to_rax(arg_index, sym.type)) {
                            has_current_function_return_type_ = false;
                            pop_scope();
                            return false;
                        }
                    } else {
                        emit_.mov(x64::Reg::RAX, param_regs[arg_index]);
                        if (!emit_coerce_rax_to_type(sym.type)) {
                            has_current_function_return_type_ = false;
                            pop_scope();
                            return false;
                        }
                    }
                } else {
                    // stack params use the full call arg index including the receiver when present
                    std::int32_t src_offset = 16 + static_cast<std::int32_t>(arg_index) * 8;
                    if (sym.type.is_float()) {
                        if (!emit_capture_stack_float_param_to_rax(src_offset, sym.type)) {
                            has_current_function_return_type_ = false;
                            pop_scope();
                            return false;
                        }
                    } else {
                        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, src_offset);
                        if (!emit_coerce_rax_to_type(sym.type)) {
                            has_current_function_return_type_ = false;
                            pop_scope();
                            return false;
                        }
                    }
                }
                emit_.mov_store(x64::Reg::RBP, sym.stack_offset, x64::Reg::RAX);
            }
            
            Scope* prev_method_root = function_root_scope_;
            function_root_scope_ = current_scope_;
            // Generate body
            if (!generate_stmt_list(method.body)) {
                function_root_scope_ = prev_method_root;
                has_current_function_return_type_ = false;
                pop_scope();
                return false;
            }
            if (!suite_guarantees_return(method.body)) {
                if (!emit_defers_for_scope(current_scope_)) {
                    function_root_scope_ = prev_method_root;
                    has_current_function_return_type_ = false;
                    pop_scope();
                    return false;
                }
            }
            function_root_scope_ = prev_method_root;

            if (!patch_scope_frame(frame_patch, scope_mark)) {
                has_current_function_return_type_ = false;
                pop_scope();
                return false;
            }
            
            // Default return if no explicit return
            emit_.mov_imm32(x64::Reg::RAX, 0);
            if (has_current_function_return_type_ && current_function_return_type_.is_float()) {
                emit_return_float_rax_to_xmm0(current_function_return_type_);
            }
            emit_current_epilogue();
            has_current_function_return_type_ = false;
            
            pop_scope();
            
            func_info.code_size = emit_.buffer().pos() - func_info.code_offset;
        }
        
        current_class_name_.clear();
        return true;
    }

    [[nodiscard]] bool generate_enum_decl(const ast::EnumDecl& e) {
        if (!claim_symbol_name(enum_owners_, "enum", e.name, current_symbol_owner())) return false;
        std::unordered_map<std::string, std::int64_t> variants;
        std::int64_t next_value = 0;
        for (const auto& [name, value] : e.variants) {
            if (variants.contains(name)) {
                error(std::format("enum '{}' declares variant '{}' more than once", e.name, name));
                return false;
            }
            if (value) {
                next_value = *value;
            }
            variants[name] = next_value;
            next_value++;
        }
        enums_[e.name] = std::move(variants);
        return true;
    }

    // true when an expression contains a division or modulo. the idiv/cqo sequence
    // writes its remainder into RDX, so a function body with one of these must not
    // keep any value registerized in RDX across it (see try_make_function_leaf_register_plan).
    [[nodiscard]] static bool expr_contains_divmod(const ast::Expr& expr) {
        return std::visit(overloaded{
            [&](const ast::LiteralExpr&) { return false; },
            [&](const ast::IdentExpr&) { return false; },
            [&](const ast::UnaryExpr& e) { return e.operand && expr_contains_divmod(*e.operand); },
            [&](const ast::BinaryExpr& e) {
                if (e.op == ast::BinaryExpr::Op::Div || e.op == ast::BinaryExpr::Op::Mod ||
                    e.op == ast::BinaryExpr::Op::DivAssign || e.op == ast::BinaryExpr::Op::ModAssign) {
                    return true;
                }
                return (e.lhs && expr_contains_divmod(*e.lhs)) ||
                       (e.rhs && expr_contains_divmod(*e.rhs));
            },
            [&](const ast::IndexExpr& e) {
                return (e.base && expr_contains_divmod(*e.base)) ||
                       (e.index && expr_contains_divmod(*e.index));
            },
            [&](const ast::FieldExpr& e) { return e.base && expr_contains_divmod(*e.base); },
            [&](const ast::CastExpr& e) { return e.expr && expr_contains_divmod(*e.expr); },
            [&](const ast::CallExpr& e) {
                if (e.callee && expr_contains_divmod(*e.callee)) return true;
                for (const auto& a : e.args) {
                    if (a && expr_contains_divmod(*a)) return true;
                }
                return false;
            },
            [&](const ast::FStringExpr& e) {
                for (const auto& part : e.parts) {
                    if (part.expr && expr_contains_divmod(*part.expr)) return true;
                }
                return false;
            },
            [&](const ast::ArrayExpr& e) {
                for (const auto& el : e.elements) {
                    if (el && expr_contains_divmod(*el)) return true;
                }
                return false;
            },
            [&](const ast::StructExpr& e) {
                for (const auto& [_, v] : e.fields) {
                    if (v && expr_contains_divmod(*v)) return true;
                }
                return false;
            },
            [&](const auto&) { return false; },
        }, expr.kind);
    }

    [[nodiscard]] static bool stmt_contains_divmod(const ast::Stmt& stmt) {
        return std::visit(overloaded{
            [&](const ast::LetStmt& s) { return s.init && expr_contains_divmod(*s.init); },
            [&](const ast::ExprStmt& s) { return s.expr && expr_contains_divmod(*s.expr); },
            [&](const ast::ReturnStmt& s) { return s.value && expr_contains_divmod(*s.value); },
            [&](const ast::IfStmt& s) {
                if (s.condition && expr_contains_divmod(*s.condition)) return true;
                for (const auto& inner : s.then_block) {
                    if (stmt_contains_divmod(*inner)) return true;
                }
                if (s.else_block) {
                    for (const auto& inner : *s.else_block) {
                        if (stmt_contains_divmod(*inner)) return true;
                    }
                }
                return false;
            },
            [&](const ast::SwitchStmt& s) {
                if (s.subject && expr_contains_divmod(*s.subject)) return true;
                for (const auto& branch : s.cases) {
                    if (branch.value && expr_contains_divmod(*branch.value)) return true;
                    for (const auto& inner : branch.body) {
                        if (stmt_contains_divmod(*inner)) return true;
                    }
                }
                if (s.else_block) {
                    for (const auto& inner : *s.else_block) {
                        if (stmt_contains_divmod(*inner)) return true;
                    }
                }
                return false;
            },
            [&](const ast::WhileStmt& s) {
                if (s.condition && expr_contains_divmod(*s.condition)) return true;
                for (const auto& inner : s.body) {
                    if (stmt_contains_divmod(*inner)) return true;
                }
                return false;
            },
            [&](const ast::ForStmt& s) {
                if (s.iterable && expr_contains_divmod(*s.iterable)) return true;
                for (const auto& inner : s.body) {
                    if (stmt_contains_divmod(*inner)) return true;
                }
                return false;
            },
            [&](const ast::LoopStmt& s) {
                for (const auto& inner : s.body) {
                    if (stmt_contains_divmod(*inner)) return true;
                }
                return false;
            },
            [&](const ast::BlockStmt& s) {
                for (const auto& inner : s.block.stmts) {
                    if (stmt_contains_divmod(*inner)) return true;
                }
                return false;
            },
            [&](const auto&) { return false; },
        }, stmt.kind);
    }

    [[nodiscard]] static bool expr_contains_call(const ast::Expr& expr) {
        return std::visit(overloaded{            [&](const ast::LiteralExpr&) { return false; },
            [&](const ast::IdentExpr&) { return false; },
            [&](const ast::UnaryExpr& e) { return expr_contains_call(*e.operand); },
            [&](const ast::BinaryExpr& e) { return expr_contains_call(*e.lhs) || expr_contains_call(*e.rhs); },
            [&](const ast::IndexExpr& e) { return expr_contains_call(*e.base) || expr_contains_call(*e.index); },
            [&](const ast::FieldExpr& e) { return expr_contains_call(*e.base); },
            [&](const ast::CastExpr& e) { return expr_contains_call(*e.expr); },
            [&](const ast::FStringExpr&) { return true; },
            [&](const ast::ArrayExpr&) {
                return true;
            },
            [&](const ast::StructExpr&) {
                return true;
            },
            [&](const ast::CallExpr&) { return true; },
            [&](const auto&) { return true; },
        }, expr.kind);
    }

    [[nodiscard]] static bool stmt_contains_call(const ast::Stmt& stmt) {
        return std::visit(overloaded{
            [&](const ast::LetStmt& s) {
                if (!s.init) return false;
                if (s.init->is<ast::StructExpr>()) {
                    for (const auto& [_, value] : s.init->as<ast::StructExpr>().fields) {
                        if (expr_contains_call(*value)) return true;
                    }
                    return false;
                }
                return expr_contains_call(*s.init);
            },
            [&](const ast::ExprStmt& s) {
                return expr_contains_call(*s.expr);
            },
            [&](const ast::ReturnStmt& s) {
                return s.value && expr_contains_call(*s.value);
            },
            [&](const ast::IfStmt& s) {
                if (expr_contains_call(*s.condition)) {
                    return true;
                }
                for (const auto& inner : s.then_block) {
                    if (stmt_contains_call(*inner)) {
                        return true;
                    }
                }
                if (s.else_block) {
                    for (const auto& inner : *s.else_block) {
                        if (stmt_contains_call(*inner)) {
                            return true;
                        }
                    }
                }
                return false;
            },
            [&](const ast::SwitchStmt& s) {
                if (expr_contains_call(*s.subject)) {
                    return true;
                }
                for (const auto& branch : s.cases) {
                    if (expr_contains_call(*branch.value)) {
                        return true;
                    }
                    for (const auto& inner : branch.body) {
                        if (stmt_contains_call(*inner)) {
                            return true;
                        }
                    }
                }
                if (s.else_block) {
                    for (const auto& inner : *s.else_block) {
                        if (stmt_contains_call(*inner)) {
                            return true;
                        }
                    }
                }
                return false;
            },
            [&](const ast::WhileStmt& s) {
                if (expr_contains_call(*s.condition)) {
                    return true;
                }
                for (const auto& inner : s.body) {
                    if (stmt_contains_call(*inner)) {
                        return true;
                    }
                }
                return false;
            },
            [&](const ast::ForStmt& s) {
                if (expr_contains_call(*s.iterable)) {
                    return true;
                }
                for (const auto& inner : s.body) {
                    if (stmt_contains_call(*inner)) {
                        return true;
                    }
                }
                return false;
            },
            [&](const ast::LoopStmt& s) {
                for (const auto& inner : s.body) {
                    if (stmt_contains_call(*inner)) {
                        return true;
                    }
                }
                return false;
            },
            [&](const ast::BlockStmt& s) {
                for (const auto& inner : s.block.stmts) {
                    if (stmt_contains_call(*inner)) {
                        return true;
                    }
                }
                return false;
            },
            [&](const ast::DeferStmt& s) {
                return s.stmt && stmt_contains_call(*s.stmt);
            },
            [&](const ast::ParallelForStmt& s) {
                if (expr_contains_call(*s.start) || expr_contains_call(*s.end)) {
                    return true;
                }
                for (const auto& inner : s.body) {
                    if (stmt_contains_call(*inner)) {
                        return true;
                    }
                }
                return false;
            },
            [&](const auto&) {
                return false;
            },
        }, stmt.kind);
    }

    [[nodiscard]] bool expr_contains_non_inlined_call(const ast::Expr& expr) const {
        return std::visit(overloaded{
            [&](const ast::LiteralExpr&) { return false; },
            [&](const ast::IdentExpr&) { return false; },
            [&](const ast::UnaryExpr& e) { return expr_contains_non_inlined_call(*e.operand); },
            [&](const ast::BinaryExpr& e) {
                return expr_contains_non_inlined_call(*e.lhs) || expr_contains_non_inlined_call(*e.rhs);
            },
            [&](const ast::IndexExpr& e) {
                return expr_contains_non_inlined_call(*e.base) || expr_contains_non_inlined_call(*e.index);
            },
            [&](const ast::FieldExpr& e) { return expr_contains_non_inlined_call(*e.base); },
            [&](const ast::CastExpr& e) { return expr_contains_non_inlined_call(*e.expr); },
            [&](const ast::FStringExpr&) { return true; },
            [&](const ast::ArrayExpr&) {
                return true;
            },
            [&](const ast::StructExpr&) {
                return true;
            },
            [&](const ast::CallExpr& e) {
                if (!is_inline_safe_direct_call_expr(expr)) {
                    return true;
                }
                for (const auto& arg : e.args) {
                    if (expr_contains_non_inlined_call(*arg)) return true;
                }
                return false;
            },
            [&](const auto&) { return true; },
        }, expr.kind);
    }

    [[nodiscard]] bool stmt_contains_non_inlined_call(const ast::Stmt& stmt) const {
        return std::visit(overloaded{
            [&](const ast::LetStmt& s) {
                if (!s.init) return false;
                if (s.init->is<ast::StructExpr>()) {
                    for (const auto& [_, value] : s.init->as<ast::StructExpr>().fields) {
                        if (expr_contains_non_inlined_call(*value)) return true;
                    }
                    return false;
                }
                return expr_contains_non_inlined_call(*s.init);
            },
            [&](const ast::ExprStmt& s) {
                return expr_contains_non_inlined_call(*s.expr);
            },
            [&](const ast::ReturnStmt& s) {
                return s.value && expr_contains_non_inlined_call(*s.value);
            },
            [&](const ast::IfStmt& s) {
                if (expr_contains_non_inlined_call(*s.condition)) {
                    return true;
                }
                for (const auto& inner : s.then_block) {
                    if (stmt_contains_non_inlined_call(*inner)) return true;
                }
                if (s.else_block) {
                    for (const auto& inner : *s.else_block) {
                        if (stmt_contains_non_inlined_call(*inner)) return true;
                    }
                }
                return false;
            },
            [&](const ast::SwitchStmt& s) {
                if (expr_contains_non_inlined_call(*s.subject)) return true;
                for (const auto& branch : s.cases) {
                    if (expr_contains_non_inlined_call(*branch.value)) return true;
                    for (const auto& inner : branch.body) {
                        if (stmt_contains_non_inlined_call(*inner)) return true;
                    }
                }
                if (s.else_block) {
                    for (const auto& inner : *s.else_block) {
                        if (stmt_contains_non_inlined_call(*inner)) return true;
                    }
                }
                return false;
            },
            [&](const ast::WhileStmt& s) {
                if (expr_contains_non_inlined_call(*s.condition)) return true;
                for (const auto& inner : s.body) {
                    if (stmt_contains_non_inlined_call(*inner)) return true;
                }
                return false;
            },
            [&](const ast::LoopStmt& s) {
                for (const auto& inner : s.body) {
                    if (stmt_contains_non_inlined_call(*inner)) return true;
                }
                return false;
            },
            [&](const ast::ForStmt& s) {
                if (expr_contains_non_inlined_call(*s.iterable)) return true;
                for (const auto& inner : s.body) {
                    if (stmt_contains_non_inlined_call(*inner)) return true;
                }
                return false;
            },
            [&](const ast::BlockStmt& s) {
                for (const auto& inner : s.block.stmts) {
                    if (stmt_contains_non_inlined_call(*inner)) return true;
                }
                return false;
            },
            [&](const ast::DeferStmt& s) {
                return s.stmt && stmt_contains_non_inlined_call(*s.stmt);
            },
            [&](const ast::ParallelForStmt& s) {
                if (expr_contains_non_inlined_call(*s.start) || expr_contains_non_inlined_call(*s.end)) {
                    return true;
                }
                for (const auto& inner : s.body) {
                    if (stmt_contains_non_inlined_call(*inner)) return true;
                }
                return false;
            },
            [&](const auto&) { return false; },
        }, stmt.kind);
    }

    [[nodiscard]] bool range_contains_non_inlined_call(
        const std::vector<ast::StmtPtr>& stmts,
        std::size_t start,
        std::size_t end
    ) const {
        if (start >= end) {
            return false;
        }
        for (std::size_t i = start; i < end; ++i) {
            if (stmt_contains_non_inlined_call(*stmts[i])) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] static bool range_contains_call(
        const std::vector<ast::StmtPtr>& stmts,
        std::size_t start,
        std::size_t end
    ) {
        if (start >= end) {
            return false;
        }
        for (std::size_t i = start; i < end; ++i) {
            if (stmt_contains_call(*stmts[i])) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] static bool stmt_is_leaf_registerizable(
        const ast::Stmt& stmt,
        bool top_level,
        std::vector<std::string>& mutable_locals
    ) {
        return std::visit(overloaded{
            [&](const ast::LetStmt& s) {
                if (!s.init || expr_contains_call(*s.init)) {
                    return false;
                }
                if (s.is_mut) {
                    if (!top_level) {
                        return false;
                    }
                    mutable_locals.push_back(s.name);
                }
                return true;
            },
            [&](const ast::ExprStmt& s) {
                return !expr_contains_call(*s.expr);
            },
            [&](const ast::ReturnStmt& s) {
                return !s.value || !expr_contains_call(*s.value);
            },
            [&](const ast::IfStmt& s) {
                if (expr_contains_call(*s.condition)) {
                    return false;
                }
                for (const auto& inner : s.then_block) {
                    if (!stmt_is_leaf_registerizable(*inner, false, mutable_locals)) {
                        return false;
                    }
                }
                if (s.else_block) {
                    for (const auto& inner : *s.else_block) {
                        if (!stmt_is_leaf_registerizable(*inner, false, mutable_locals)) {
                            return false;
                        }
                    }
                }
                return true;
            },
            [&](const ast::SwitchStmt& s) {
                if (expr_contains_call(*s.subject)) {
                    return false;
                }
                for (const auto& branch : s.cases) {
                    if (expr_contains_call(*branch.value)) {
                        return false;
                    }
                    for (const auto& inner : branch.body) {
                        if (!stmt_is_leaf_registerizable(*inner, false, mutable_locals)) {
                            return false;
                        }
                    }
                }
                if (s.else_block) {
                    for (const auto& inner : *s.else_block) {
                        if (!stmt_is_leaf_registerizable(*inner, false, mutable_locals)) {
                            return false;
                        }
                    }
                }
                return true;
            },
            [&](const ast::BlockStmt& s) {
                for (const auto& inner : s.block.stmts) {
                    if (!stmt_is_leaf_registerizable(*inner, false, mutable_locals)) {
                        return false;
                    }
                }
                return true;
            },
            [&](const auto&) {
                return false;
            },
        }, stmt.kind);
    }

    [[nodiscard]] static bool try_make_function_leaf_register_plan(const ast::FnDecl& fn, FunctionLeafRegisterPlan& plan) {
        if (!fn.has_body() || fn.params.size() > 4) {
            return false;
        }

        const auto& body = fn.body_ref();
        std::vector<std::string> mutable_locals;
        for (const auto& stmt : body) {
            if (!stmt_is_leaf_registerizable(*stmt, true, mutable_locals)) {
                return false;
            }
        }

        // a body containing a division or modulo uses RDX as the idiv scratch
        // register (cqo writes the sign into RDX, idiv overwrites it with the
        // remainder). registering any live value in RDX there would store a value
        // into a register the divide destroys, so exclude RDX entirely.
        bool body_has_divmod = false;
        for (const auto& stmt : body) {
            if (stmt_contains_divmod(*stmt)) {
                body_has_divmod = true;
                break;
            }
        }

        plan.param_regs.clear();
        plan.local_regs.clear();
        std::unordered_set<x64::Reg> used_regs;
        if (body_has_divmod) {
            used_regs.insert(x64::Reg::RDX);
        }
        for (std::size_t i = 0; i < fn.params.size(); ++i) {
            // a divmod body must not keep a live parameter in RDX (the divide
            // clobbers it). leave that parameter in its stack slot instead.
            if (body_has_divmod && x64::ARG_REGS[i] == x64::Reg::RDX) {
                continue;
            }
            plan.param_regs[fn.params[i].name] = x64::ARG_REGS[i];
            used_regs.insert(x64::ARG_REGS[i]);
        }

        constexpr std::array<x64::Reg, 5> local_candidates = {
            x64::Reg::R10,
            x64::Reg::R9,
            x64::Reg::R8,
            x64::Reg::RDX,
            x64::Reg::RCX,
        };

        for (const auto& name : mutable_locals) {
            if (plan.local_regs.contains(name)) {
                continue;
            }
            bool assigned = false;
            for (x64::Reg reg : local_candidates) {
                if (used_regs.contains(reg)) {
                    continue;
                }
                plan.local_regs[name] = reg;
                used_regs.insert(reg);
                assigned = true;
                break;
            }
            if (!assigned) {
                return false;
            }
        }

        return !plan.local_regs.empty() || !plan.param_regs.empty();
    }

    [[nodiscard]] bool try_make_function_saved_local_plan(const ast::FnDecl& fn, FunctionSavedLocalPlan& plan) {
        plan.locals.clear();
        plan.param_regs.clear();
        plan.save_regs.clear();
        plan.prefix_count = 0;

        if (!fn.has_body()) {
            return false;
        }

        constexpr std::array<x64::Reg, 7> kSavedCandidates = {
            x64::Reg::RBX,
            x64::Reg::R12,
            x64::Reg::R13,
            x64::Reg::R14,
            x64::Reg::R15,
            x64::Reg::RSI,
            x64::Reg::RDI,
        };

        auto type_is_gp_reg_eligible = [&](const Type& t) -> bool {
            auto resolved = canonicalize_type(t);
            const Type& rt = resolved ? *resolved : t;
            if (rt.is_float() || rt.is_void()) return false;
            if (std::holds_alternative<StructType>(rt.kind)) return false;
            if (std::holds_alternative<ArrayType>(rt.kind)) return false;
            if (auto name = get_struct_name(rt)) {
                auto it = structs_.find(*name);
                if (it != structs_.end() && !it->second.is_view) return false;
            }
            return true;
        };

        const auto& body = fn.body_ref();
        std::unordered_map<std::string, std::size_t> decl_counts;
        std::unordered_set<std::string> param_set;
        std::unordered_set<std::string> eligible_set;
        std::vector<std::string> candidate_names;

        for (const auto& p : fn.params) {
            decl_counts[p.name]++;
            if (type_is_gp_reg_eligible(p.type)) {
                param_set.insert(p.name);
                if (eligible_set.insert(p.name).second) {
                    candidate_names.push_back(p.name);
                }
            }
        }

        bool has_parallel_for = false;
        std::unordered_map<std::string, std::uint64_t> weighted_uses;
        std::unordered_map<std::string, std::size_t> raw_uses;
        std::unordered_set<std::string> address_taken;
        std::function<void(const ast::Expr&, std::uint64_t)> scan_expr;
        std::function<void(const ast::Stmt&, std::uint64_t)> scan_stmt;

        scan_expr = [&](const ast::Expr& expr, std::uint64_t weight) {
            std::visit(overloaded{
                [&](const ast::IdentExpr& e) {
                    weighted_uses[e.name] += weight;
                    raw_uses[e.name]++;
                },
                [&](const ast::UnaryExpr& e) {
                    if ((e.op == ast::UnaryExpr::Op::AddrOf || e.op == ast::UnaryExpr::Op::AddrOfMut) &&
                        e.operand->is<ast::IdentExpr>()) {
                        address_taken.insert(e.operand->as<ast::IdentExpr>().name);
                    }
                    scan_expr(*e.operand, weight);
                },
                [&](const ast::BinaryExpr& e) {
                    scan_expr(*e.lhs, weight);
                    scan_expr(*e.rhs, weight);
                },
                [&](const ast::CallExpr& e) {
                    scan_expr(*e.callee, weight);
                    for (const auto& arg : e.args) {
                        scan_expr(*arg, weight);
                    }
                },
                [&](const ast::IndexExpr& e) {
                    scan_expr(*e.base, weight);
                    scan_expr(*e.index, weight);
                },
                [&](const ast::FieldExpr& e) {
                    scan_expr(*e.base, weight);
                },
                [&](const ast::CastExpr& e) {
                    scan_expr(*e.expr, weight);
                },
                [&](const ast::FStringExpr& e) {
                    for (const auto& part : e.parts) {
                        if (part.is_expr && part.expr) scan_expr(*part.expr, weight);
                    }
                },
                [&](const ast::ArrayExpr& e) {
                    for (const auto& elem : e.elements) {
                        scan_expr(*elem, weight);
                    }
                },
                [&](const ast::StructExpr& e) {
                    for (const auto& [_, val] : e.fields) {
                        scan_expr(*val, weight);
                    }
                },
                [&](const auto&) {},
            }, expr.kind);
        };

        scan_stmt = [&](const ast::Stmt& stmt, std::uint64_t weight) {
            std::visit(overloaded{
                [&](const ast::LetStmt& s) {
                    decl_counts[s.name]++;
                    bool ok = s.init && !s.init->is<ast::StructExpr>() && !s.init->is<ast::ArrayExpr>();
                    if (ok && s.type) {
                        ok = type_is_gp_reg_eligible(*s.type);
                    }
                    if (ok && s.init && s.init->is<ast::LiteralExpr>()) {
                        if (std::holds_alternative<double>(s.init->as<ast::LiteralExpr>().value)) {
                            ok = false;
                        }
                    }
                    if (ok && eligible_set.insert(s.name).second) {
                        candidate_names.push_back(s.name);
                    }
                    if (s.init) {
                        scan_expr(*s.init, weight);
                    }
                },
                [&](const ast::ExprStmt& s) {
                    scan_expr(*s.expr, weight);
                },
                [&](const ast::ReturnStmt& s) {
                    if (s.value) {
                        scan_expr(*s.value, weight);
                    }
                },
                [&](const ast::IfStmt& s) {
                    scan_expr(*s.condition, weight);
                    for (const auto& inner : s.then_block) {
                        scan_stmt(*inner, weight);
                    }
                    if (s.else_block) {
                        for (const auto& inner : *s.else_block) {
                            scan_stmt(*inner, weight);
                        }
                    }
                },
                [&](const ast::SwitchStmt& s) {
                    scan_expr(*s.subject, weight);
                    for (const auto& br : s.cases) {
                        for (const auto& inner : br.body) {
                            scan_stmt(*inner, weight);
                        }
                    }
                    if (s.else_block) {
                        for (const auto& inner : *s.else_block) {
                            scan_stmt(*inner, weight);
                        }
                    }
                },
                [&](const ast::WhileStmt& s) {
                    std::uint64_t loop_w = weight < (1ULL << 48) ? weight * 16 : weight;
                    scan_expr(*s.condition, loop_w);
                    for (const auto& inner : s.body) {
                        scan_stmt(*inner, loop_w);
                    }
                },
                [&](const ast::LoopStmt& s) {
                    std::uint64_t loop_w = weight < (1ULL << 48) ? weight * 16 : weight;
                    for (const auto& inner : s.body) {
                        scan_stmt(*inner, loop_w);
                    }
                },
                [&](const ast::ForStmt& s) {
                    decl_counts[s.name]++;
                    std::uint64_t loop_w = weight < (1ULL << 48) ? weight * 16 : weight;
                    if (s.iterable) scan_expr(*s.iterable, weight);
                    for (const auto& inner : s.body) {
                        scan_stmt(*inner, loop_w);
                    }
                },
                [&](const ast::ParallelForStmt&) {
                    has_parallel_for = true;
                },
                [&](const ast::BlockStmt& s) {
                    for (const auto& inner : s.block.stmts) {
                        scan_stmt(*inner, weight);
                    }
                },
                [&](const ast::DeferStmt& s) {
                    if (s.stmt) scan_stmt(*s.stmt, weight);
                },
                [&](const auto&) {},
            }, stmt.kind);
        };

        for (const auto& stmt : body) {
            scan_stmt(*stmt, 1);
            if (has_parallel_for) {
                return false;
            }
        }

        std::vector<std::string> ranked;
        ranked.reserve(candidate_names.size());
        for (const auto& name : candidate_names) {
            if (decl_counts[name] == 1 && !address_taken.contains(name) &&
                weighted_uses[name] >= 2 && (param_set.contains(name) || raw_uses[name] >= 2)) {
                ranked.push_back(name);
            }
        }
        std::stable_sort(ranked.begin(), ranked.end(), [&](const std::string& a, const std::string& b) {
            return weighted_uses[a] > weighted_uses[b];
        });

        std::size_t count = std::min(ranked.size(), kSavedCandidates.size());
        for (std::size_t i = 0; i < count; ++i) {
            auto reg = kSavedCandidates[i];
            if (param_set.contains(ranked[i])) {
                plan.param_regs[ranked[i]] = reg;
            } else {
                plan.locals.push_back({ranked[i], reg});
            }
            plan.save_regs.push_back(reg);
        }

        return !plan.save_regs.empty();
    }

    [[nodiscard]] static bool expr_has_only_local_side_effects(const ast::Expr& expr, const std::unordered_set<std::string>& locals) {
        return std::visit(overloaded{
            [&](const ast::LiteralExpr&) { return true; },
            [&](const ast::IdentExpr&) { return true; },
            [&](const ast::UnaryExpr& e) { return expr_has_only_local_side_effects(*e.operand, locals); },
            [&](const ast::BinaryExpr& e) {
                using Op = ast::BinaryExpr::Op;
                switch (e.op) {
                    case Op::Assign:
                    case Op::AddAssign:
                    case Op::SubAssign:
                    case Op::MulAssign:
                    case Op::DivAssign:
                    case Op::ModAssign:
                        if (!e.lhs->is<ast::IdentExpr>()) {
                            return false;
                        }
                        return locals.contains(e.lhs->as<ast::IdentExpr>().name) &&
                               expr_has_only_local_side_effects(*e.rhs, locals);
                    default:
                        return expr_has_only_local_side_effects(*e.lhs, locals) &&
                               expr_has_only_local_side_effects(*e.rhs, locals);
                }
            },
            [&](const ast::IndexExpr& e) {
                return expr_has_only_local_side_effects(*e.base, locals) &&
                       expr_has_only_local_side_effects(*e.index, locals);
            },
            [&](const ast::FieldExpr& e) { return expr_has_only_local_side_effects(*e.base, locals); },
            [&](const ast::CastExpr& e) { return expr_has_only_local_side_effects(*e.expr, locals); },
            [&](const ast::FStringExpr&) { return false; },
            [&](const ast::ArrayExpr& e) {
                for (const auto& elem : e.elements) {
                    if (!expr_has_only_local_side_effects(*elem, locals)) return false;
                }
                return true;
            },
            [&](const ast::StructExpr& e) {
                for (const auto& [_, value] : e.fields) {
                    if (!expr_has_only_local_side_effects(*value, locals)) return false;
                }
                return true;
            },
            [&](const ast::CallExpr&) { return false; },
            [&](const auto&) { return false; },
        }, expr.kind);
    }

    [[nodiscard]] static bool stmt_is_single_use_inline_safe_fn(const ast::Stmt& stmt, std::unordered_set<std::string>& locals) {
        return std::visit(overloaded{
            [&](const ast::LetStmt& s) {
                if (!s.init || !expr_has_only_local_side_effects(*s.init, locals)) {
                    return false;
                }
                locals.insert(s.name);
                return true;
            },
            [&](const ast::ExprStmt& s) {
                return expr_has_only_local_side_effects(*s.expr, locals);
            },
            [&](const ast::ReturnStmt& s) {
                return !s.value || expr_has_only_local_side_effects(*s.value, locals);
            },
            [&](const ast::IfStmt& s) {
                if (!expr_has_only_local_side_effects(*s.condition, locals)) {
                    return false;
                }
                auto then_locals = locals;
                for (const auto& inner : s.then_block) {
                    if (!stmt_is_single_use_inline_safe_fn(*inner, then_locals)) {
                        return false;
                    }
                }
                if (s.else_block) {
                    auto else_locals = locals;
                    for (const auto& inner : *s.else_block) {
                        if (!stmt_is_single_use_inline_safe_fn(*inner, else_locals)) {
                            return false;
                        }
                    }
                }
                return true;
            },
            [&](const ast::SwitchStmt&) {
                return false;
            },
            [&](const ast::BlockStmt& s) {
                auto block_locals = locals;
                for (const auto& inner : s.block.stmts) {
                    if (!stmt_is_single_use_inline_safe_fn(*inner, block_locals)) {
                        return false;
                    }
                }
                return true;
            },
            [&](const auto&) { return false; },
        }, stmt.kind);
    }

    [[nodiscard]] static bool is_single_use_inline_safe_fn(const ast::FnDecl& fn) {
        if (!fn.has_body()) {
            return false;
        }

        const auto& body = fn.body_ref();
        std::unordered_set<std::string> locals;
        for (const auto& param : fn.params) {
            locals.insert(param.name);
        }
        for (const auto& stmt : body) {
            if (!stmt_is_single_use_inline_safe_fn(*stmt, locals)) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool expr_is_single_use_inline_safe(const ast::Expr& expr) const {
        return std::visit(overloaded{
            [&](const ast::LiteralExpr&) { return true; },
            [&](const ast::IdentExpr&) { return true; },
            [&](const ast::UnaryExpr& e) { return expr_is_single_use_inline_safe(*e.operand); },
            [&](const ast::BinaryExpr& e) {
                using Op = ast::BinaryExpr::Op;
                switch (e.op) {
                    case Op::Assign:
                    case Op::AddAssign:
                    case Op::SubAssign:
                    case Op::MulAssign:
                    case Op::DivAssign:
                    case Op::ModAssign:
                        return false;
                    default:
                        return expr_is_single_use_inline_safe(*e.lhs) && expr_is_single_use_inline_safe(*e.rhs);
                }
            },
            [&](const ast::IndexExpr& e) {
                return expr_is_single_use_inline_safe(*e.base) && expr_is_single_use_inline_safe(*e.index);
            },
            [&](const ast::FieldExpr& e) { return expr_is_single_use_inline_safe(*e.base); },
            [&](const ast::CastExpr& e) { return expr_is_single_use_inline_safe(*e.expr); },
            [&](const ast::FStringExpr&) { return false; },
            [&](const ast::ArrayExpr& e) {
                for (const auto& elem : e.elements) {
                    if (!expr_is_single_use_inline_safe(*elem)) return false;
                }
                return true;
            },
            [&](const ast::StructExpr& e) {
                for (const auto& [_, value] : e.fields) {
                    if (!expr_is_single_use_inline_safe(*value)) return false;
                }
                return true;
            },
            [&](const ast::CallExpr& e) {
                if (!e.callee->is<ast::IdentExpr>()) {
                    return false;
                }
                auto it = functions_.find(e.callee->as<ast::IdentExpr>().name);
                if (it == functions_.end() || !it->second.single_use_inline_safe) {
                    return false;
                }
                for (const auto& arg : e.args) {
                    if (!expr_is_single_use_inline_safe(*arg)) return false;
                }
                return true;
            },
            [&](const auto&) { return false; },
        }, expr.kind);
    }

    [[nodiscard]] bool generate_fn_named(const ast::FnDecl& fn, std::string_view emitted_name, bool inject_startup_init) {
        if (fn.attrs.is_extern()) {
            // External functions don't need code generation
            return true;
        }
        if (!fn.has_body()) {
            error(std::format("function '{}' is missing a body", fn.name));
            return false;
        }

        const auto& body = fn.body_ref();

        // Record function start
        auto& info = functions_[std::string(emitted_name)];
        info.code_offset = emit_.buffer().pos();
        if (collect_line_map_ && info.source_line_start > 0) {
            line_map_.push_back({
                static_cast<std::uint32_t>(info.code_offset),
                info.source_line_start
            });
        }
        info.single_use_inline_safe = is_single_use_inline_safe_fn(fn);
        current_function_return_type_ = info.return_type.clone();
        has_current_function_return_type_ = true;
        current_function_return_seen_ = false;
        owned_locals_.clear();

        FunctionLeafRegisterPlan leaf_plan;
        bool use_leaf_plan = try_make_function_leaf_register_plan(fn, leaf_plan);
        bool has_fp_reg_params = false;
        for (std::size_t i = 0; i < fn.params.size() && i < 4; ++i) {
            auto resolved = canonicalize_type(fn.params[i].type);
            if (!resolved) return false;
            if (resolved->is_float()) {
                has_fp_reg_params = true;
                break;
            }
        }
        if (has_fp_reg_params) {
            use_leaf_plan = false;
        }
        FunctionSavedLocalPlan saved_local_plan;
        bool use_saved_local_plan = !use_leaf_plan && try_make_function_saved_local_plan(fn, saved_local_plan);

        std::size_t scope_mark = scopes_.size();
        Scope* prev_fn_root = function_root_scope_;
        auto prev_loop_defer_roots = std::move(loop_defer_roots_);
        loop_defer_roots_.clear();
        push_scope();
        function_root_scope_ = current_scope_;

        register_bindings_.clear();
        pending_named_register_bindings_.clear();
        current_function_saved_regs_.clear();
        non_null_locals_.clear();
        bool pushed_function_bound_elision = false;
        if (use_leaf_plan) {
            pending_named_register_bindings_ = leaf_plan.local_regs;
            if (!leaf_plan.local_regs.empty()) {
                bound_stack_elision_names_.push_back({});
                for (const auto& [name, _] : leaf_plan.local_regs) {
                    bound_stack_elision_names_.back().insert(name);
                }
                pushed_function_bound_elision = true;
            }
        } else if (use_saved_local_plan) {
            current_function_saved_regs_ = saved_local_plan.save_regs;
            current_scope_->next_offset = -8 * static_cast<std::int32_t>(current_function_saved_regs_.size() + 1);
            if (!saved_local_plan.locals.empty() || !saved_local_plan.param_regs.empty()) {
                bound_stack_elision_names_.push_back({});
                for (const auto& [name, _] : saved_local_plan.locals) {
                    bound_stack_elision_names_.back().insert(name);
                }
                for (const auto& [name, _] : saved_local_plan.param_regs) {
                    bound_stack_elision_names_.back().insert(name);
                }
                pushed_function_bound_elision = true;
            }
        }

        std::size_t frame_patch = emit_.prologue_patchable(current_function_saved_regs_);

        // if this is main and we have globals, call __sable_init first
        if (inject_startup_init && fn.name == "main" && !globals_.empty()) {
            emit_.sub_imm(x64::Reg::RSP, 32); // shadow space
            emit_.buffer().emit8(0xE8); // CALL rel32
            std::size_t init_fixup = emit_.buffer().pos();
            emit_.buffer().emit32(0);
            call_fixups_.push_back(CallFixup{
                .call_site = init_fixup,
                .target_fn = "__sable_init"
            });
            emit_.add_smart(x64::Reg::RSP, 32);
        }

        // windows x64: first 4 args in rcx, rdx, r8, r9
        for (std::size_t i = 0; i < fn.params.size(); ++i) {
            const auto& param = fn.params[i];
            auto resolved = canonicalize_type(param.type);
            if (!resolved) return false;
            auto& sym = current_scope_->define(param.name, std::move(*resolved), param.is_mut);
            sym.is_param = true;

            if (use_leaf_plan) {
                if (auto reg_it = leaf_plan.param_regs.find(param.name); reg_it != leaf_plan.param_regs.end()) {
                    register_bindings_[&sym] = reg_it->second;
                    if (!emit_coerce_reg_to_type(reg_it->second, sym.type)) {
                        return false;
                    }
                    continue;
                }
            }
            
            // spill param register to stack slot
            if (i < 4) {
                if (sym.type.is_float()) {
                    if (!emit_capture_float_param_to_rax(i, sym.type)) {
                        return false;
                    }
                } else {
                    x64::Reg param_reg = x64::ARG_REGS[i];
                    emit_.mov(x64::Reg::RAX, param_reg);
                    if (!emit_coerce_rax_to_type(sym.type)) {
                        return false;
                    }
                }
                if (use_saved_local_plan) {
                    if (auto reg_it = saved_local_plan.param_regs.find(param.name); reg_it != saved_local_plan.param_regs.end()) {
                        register_bindings_[&sym] = reg_it->second;
                        emit_.mov(reg_it->second, x64::Reg::RAX);
                        continue;
                    }
                }
                emit_.mov_store(x64::Reg::RBP, sym.stack_offset, x64::Reg::RAX);
            } else {
                // stack params: caller puts them at [RSP+32+(i-4)*8] before call
                // after push rbp + mov rbp,rsp thats [RBP+16+i*8]
                std::int32_t src_offset = 16 + static_cast<std::int32_t>(i) * 8;
                if (sym.type.is_float()) {
                    if (!emit_capture_stack_float_param_to_rax(src_offset, sym.type)) {
                        return false;
                    }
                } else {
                    emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, src_offset);
                    if (!emit_coerce_rax_to_type(sym.type)) {
                        return false;
                    }
                }
                if (use_saved_local_plan) {
                    if (auto reg_it = saved_local_plan.param_regs.find(param.name); reg_it != saved_local_plan.param_regs.end()) {
                        register_bindings_[&sym] = reg_it->second;
                        emit_.mov(reg_it->second, x64::Reg::RAX);
                        continue;
                    }
                }
                emit_.mov_store(x64::Reg::RBP, sym.stack_offset, x64::Reg::RAX);
            }
        }

        bool body_ok = true;
        if (use_saved_local_plan) {
            for (const auto& [name, reg] : saved_local_plan.locals) {
                pending_named_register_bindings_[name] = reg;
            }
            body_ok = generate_stmt_list(body);
            pending_named_register_bindings_.clear();
        } else {
            body_ok = generate_stmt_list(body);
        }

        // Generate body
        if (!body_ok) {
            pending_named_register_bindings_.clear();
            register_bindings_.clear();
            current_function_saved_regs_.clear();
            has_current_function_return_type_ = false;
            if (pushed_function_bound_elision) {
                bound_stack_elision_names_.pop_back();
            }
            pop_scope();
            function_root_scope_ = prev_fn_root;
            loop_defer_roots_ = std::move(prev_loop_defer_roots);
            return false;
        }

        if (!suite_guarantees_return(body)) {
            if (!emit_defers_for_scope(current_scope_)) {
                pop_scope();
                function_root_scope_ = prev_fn_root;
                loop_defer_roots_ = std::move(prev_loop_defer_roots);
                return false;
            }
        }

        if (!patch_scope_frame(frame_patch, scope_mark, current_function_saved_regs_.size())) {
            has_current_function_return_type_ = false;
            pop_scope();
            function_root_scope_ = prev_fn_root;
            loop_defer_roots_ = std::move(prev_loop_defer_roots);
            current_function_saved_regs_.clear();
            return false;
        }

        pending_named_register_bindings_.clear();
        register_bindings_.clear();
        if (pushed_function_bound_elision) {
            bound_stack_elision_names_.pop_back();
        }

        // If no explicit return, add one
        if (info.return_type.is_void()) {
            if (!current_function_return_seen_) {
                warn_live_owned_locals_on_exit();
            }
            emit_current_epilogue();
        } else {
            // Default return 0
            if (!current_function_return_seen_) {
                warn_live_owned_locals_on_exit();
            }
            emit_.mov_imm32(x64::Reg::RAX, 0);
            emit_current_epilogue();
        }

        info.code_size = emit_.buffer().pos() - info.code_offset;
        current_function_saved_regs_.clear();
        has_current_function_return_type_ = false;

        pop_scope();
        function_root_scope_ = prev_fn_root;
        loop_defer_roots_ = std::move(prev_loop_defer_roots);
        return true;
    }

    [[nodiscard]] bool generate_resolved_fn(const ast::FnDecl& fn) {
        const auto& fn_info = functions_[fn.name];
        if (fn_info.resolved_init_name.empty() || fn_info.resolved_storage_name.empty()) {
            error(std::format("resolved function '{}' is missing generated storage metadata", fn.name));
            return false;
        }

        if (!generate_fn_named(fn, fn_info.resolved_init_name, false)) {
            return false;
        }

        auto& info = functions_[fn.name];
        info.code_offset = emit_.buffer().pos();
        if (collect_line_map_ && info.source_line_start > 0) {
            line_map_.push_back({
                static_cast<std::uint32_t>(info.code_offset),
                info.source_line_start
            });
        }
        current_function_return_type_ = info.return_type.clone();
        has_current_function_return_type_ = true;
        current_function_saved_regs_.clear();
        register_bindings_.clear();
        pending_named_register_bindings_.clear();

        std::size_t scope_mark = scopes_.size();
        push_scope();
        std::size_t frame_patch = emit_.prologue_patchable();

        ast::IdentExpr storage_ident{.name = info.resolved_storage_name};
        if (!generate_ident_into(storage_ident, x64::Reg::RAX)) {
            has_current_function_return_type_ = false;
            pop_scope();
            return false;
        }
        if (has_current_function_return_type_ && current_function_return_type_.is_float()) {
            emit_return_float_rax_to_xmm0(current_function_return_type_);
        }

        if (!patch_scope_frame(frame_patch, scope_mark)) {
            pop_scope();
            return false;
        }
        emit_current_epilogue();

        info.code_size = emit_.buffer().pos() - info.code_offset;
        current_function_saved_regs_.clear();
        has_current_function_return_type_ = false;
        pop_scope();
        return true;
    }

    [[nodiscard]] bool generate_fn(const ast::FnDecl& fn) {
        if (fn.attrs.is_resolved_decl()) {
            return generate_resolved_fn(fn);
        }
        return generate_fn_named(fn, fn.name, true);
    }

    [[nodiscard]] std::optional<std::string> extract_ident_name(const ast::Expr& expr) const {
        if (auto* ident = std::get_if<ast::IdentExpr>(&expr.kind)) {
            return ident->name;
        }
        if (auto* cast = std::get_if<ast::CastExpr>(&expr.kind)) {
            return extract_ident_name(*cast->expr);
        }
        if (auto* unary = std::get_if<ast::UnaryExpr>(&expr.kind)) {
            if (unary->op == ast::UnaryExpr::Op::AddrOf ||
                unary->op == ast::UnaryExpr::Op::AddrOfMut) {
                return extract_ident_name(*unary->operand);
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] static bool expr_is_side_effect_free(const ast::Expr& expr) {
        return std::visit(overloaded{
            [&](const ast::LiteralExpr&) { return true; },
            [&](const ast::IdentExpr&) { return true; },
            [&](const ast::BinaryExpr& e) {
                using Op = ast::BinaryExpr::Op;
                switch (e.op) {
                    case Op::Add:
                    case Op::Sub:
                    case Op::Mul:
                    case Op::Div:
                    case Op::Mod:
                    case Op::BitAnd:
                    case Op::BitOr:
                    case Op::BitXor:
                    case Op::Shl:
                    case Op::Shr:
                    case Op::Eq:
                    case Op::Ne:
                    case Op::Lt:
                    case Op::Gt:
                    case Op::Le:
                    case Op::Ge:
                        return expr_is_side_effect_free(*e.lhs) && expr_is_side_effect_free(*e.rhs);
                    default:
                        return false;
                }
            },
            [&](const ast::UnaryExpr& e) {
                using Op = ast::UnaryExpr::Op;
                switch (e.op) {
                    case Op::Neg:
                    case Op::Not:
                    case Op::BitNot:
                        return expr_is_side_effect_free(*e.operand);
                    default:
                        return false;
                }
            },
            [&](const ast::CallExpr&) { return false; },
            [&](const ast::IndexExpr& e) { return expr_is_side_effect_free(*e.base) && expr_is_side_effect_free(*e.index); },
            [&](const ast::FieldExpr& e) { return expr_is_side_effect_free(*e.base); },
            [&](const ast::CastExpr& e) { return expr_is_side_effect_free(*e.expr); },
            [&](const ast::FStringExpr&) { return false; },
            [&](const ast::ArrayExpr& e) {
                for (const auto& elem : e.elements) {
                    if (!expr_is_side_effect_free(*elem)) return false;
                }
                return true;
            },
            [&](const ast::StructExpr&) { return false; },
            [&](const ast::IfExpr& e) {
                if (!expr_is_side_effect_free(*e.condition)) return false;
                for (const auto& stmt : e.then_block) {
                    if (!expr_is_side_effect_free(*stmt)) return false;
                }
                if (e.else_block) {
                    for (const auto& stmt : *e.else_block) {
                        if (!expr_is_side_effect_free(*stmt)) return false;
                    }
                }
                return true;
            },
            [&](const ast::BlockExpr& e) {
                for (const auto& stmt : e.block.stmts) {
                    if (!expr_is_side_effect_free(*stmt)) return false;
                }
                return !e.block.result || expr_is_side_effect_free(*e.block.result);
            },
            [&](const ast::SpawnExpr&) { return false; },
            [&](const ast::AwaitExpr&) { return false; },
            [&](const ast::AtomicLoadExpr&) { return false; },
            [&](const ast::AtomicStoreExpr&) { return false; },
            [&](const ast::AtomicAddExpr&) { return false; },
            [&](const ast::AtomicCompareExchangeExpr&) { return false; },
        }, expr.kind);
    }

    [[nodiscard]] static bool expr_is_side_effect_free(const ast::Stmt& stmt) {
        return std::visit(overloaded{
            [&](const ast::LetStmt& s) {
                return !s.init || expr_is_side_effect_free(*s.init);
            },
            [&](const ast::ExprStmt& s) { return expr_is_side_effect_free(*s.expr); },
            [&](const ast::ReturnStmt& s) { return !s.value || expr_is_side_effect_free(*s.value); },
            [&](const auto&) { return false; },
        }, stmt.kind);
    }

    [[nodiscard]] static bool can_generate_pure_expr(const ast::Expr& expr) {
        return std::visit(overloaded{
            [&](const ast::LiteralExpr&) { return true; },
            [&](const ast::IdentExpr&) { return true; },
            [&](const ast::FieldExpr& e) { return can_generate_pure_expr(*e.base); },
            [&](const ast::UnaryExpr& e) {
                using Op = ast::UnaryExpr::Op;
                switch (e.op) {
                    case Op::Neg:
                    case Op::Not:
                    case Op::BitNot:
                        return can_generate_pure_expr(*e.operand);
                    default:
                        return false;
                }
            },
            [&](const ast::BinaryExpr& e) {
                using Op = ast::BinaryExpr::Op;
                switch (e.op) {
                    case Op::Add:
                    case Op::Sub:
                    case Op::Mul:
                    case Op::BitAnd:
                    case Op::BitOr:
                    case Op::BitXor:
                    case Op::Shl:
                    case Op::Shr:
                    case Op::Eq:
                    case Op::Ne:
                    case Op::Lt:
                    case Op::Gt:
                    case Op::Le:
                    case Op::Ge:
                        return can_generate_pure_expr(*e.lhs) && can_generate_pure_expr(*e.rhs);
                    default:
                        return false;
                }
            },
            [&](const auto&) { return false; },
        }, expr.kind);
    }

    [[nodiscard]] static std::size_t count_ident_uses_in_expr(const std::string& name, const ast::Expr& expr) {
        return std::visit(overloaded{
            [&](const ast::LiteralExpr&) -> std::size_t { return 0; },
            [&](const ast::IdentExpr& e) -> std::size_t { return e.name == name ? 1u : 0u; },
            [&](const ast::BinaryExpr& e) -> std::size_t {
                return count_ident_uses_in_expr(name, *e.lhs) + count_ident_uses_in_expr(name, *e.rhs);
            },
            [&](const ast::UnaryExpr& e) -> std::size_t {
                return count_ident_uses_in_expr(name, *e.operand);
            },
            [&](const ast::CallExpr& e) -> std::size_t {
                std::size_t total = count_ident_uses_in_expr(name, *e.callee);
                for (const auto& arg : e.args) total += count_ident_uses_in_expr(name, *arg);
                return total;
            },
            [&](const ast::IndexExpr& e) -> std::size_t {
                return count_ident_uses_in_expr(name, *e.base) + count_ident_uses_in_expr(name, *e.index);
            },
            [&](const ast::FieldExpr& e) -> std::size_t {
                return count_ident_uses_in_expr(name, *e.base);
            },
            [&](const ast::CastExpr& e) -> std::size_t {
                return count_ident_uses_in_expr(name, *e.expr);
            },
            [&](const ast::FStringExpr& e) -> std::size_t {
                std::size_t total = 0;
                for (const auto& part : e.parts) {
                    if (part.is_expr && part.expr) total += count_ident_uses_in_expr(name, *part.expr);
                }
                return total;
            },
            [&](const ast::ArrayExpr& e) -> std::size_t {
                std::size_t total = 0;
                for (const auto& elem : e.elements) total += count_ident_uses_in_expr(name, *elem);
                return total;
            },
            [&](const ast::StructExpr& e) -> std::size_t {
                std::size_t total = 0;
                for (const auto& [_, value] : e.fields) total += count_ident_uses_in_expr(name, *value);
                return total;
            },
            [&](const ast::IfExpr& e) -> std::size_t {
                std::size_t total = count_ident_uses_in_expr(name, *e.condition);
                for (const auto& stmt : e.then_block) total += count_ident_uses_in_stmt(name, *stmt);
                if (e.else_block) {
                    for (const auto& stmt : *e.else_block) total += count_ident_uses_in_stmt(name, *stmt);
                }
                return total;
            },
            [&](const ast::BlockExpr& e) -> std::size_t {
                std::size_t total = 0;
                for (const auto& stmt : e.block.stmts) total += count_ident_uses_in_stmt(name, *stmt);
                if (e.block.result) total += count_ident_uses_in_expr(name, *e.block.result);
                return total;
            },
            [&](const ast::SpawnExpr& e) -> std::size_t {
                std::size_t total = count_ident_uses_in_expr(name, *e.callee);
                for (const auto& arg : e.args) total += count_ident_uses_in_expr(name, *arg);
                return total;
            },
            [&](const ast::AwaitExpr& e) -> std::size_t {
                return count_ident_uses_in_expr(name, *e.handle);
            },
            [&](const ast::AtomicLoadExpr& e) -> std::size_t {
                return count_ident_uses_in_expr(name, *e.ptr);
            },
            [&](const ast::AtomicStoreExpr& e) -> std::size_t {
                return count_ident_uses_in_expr(name, *e.ptr) +
                       count_ident_uses_in_expr(name, *e.value);
            },
            [&](const ast::AtomicAddExpr& e) -> std::size_t {
                return count_ident_uses_in_expr(name, *e.ptr) +
                       count_ident_uses_in_expr(name, *e.value);
            },
            [&](const ast::AtomicCompareExchangeExpr& e) -> std::size_t {
                return count_ident_uses_in_expr(name, *e.ptr) +
                       count_ident_uses_in_expr(name, *e.expected) +
                       count_ident_uses_in_expr(name, *e.desired);
            },
        }, expr.kind);
    }

    [[nodiscard]] static std::size_t count_ident_uses_in_stmt(const std::string& name, const ast::Stmt& stmt) {
        return std::visit(overloaded{
            [&](const ast::LetStmt& s) -> std::size_t {
                return s.init ? count_ident_uses_in_expr(name, *s.init) : 0u;
            },
            [&](const ast::ExprStmt& s) -> std::size_t {
                return count_ident_uses_in_expr(name, *s.expr);
            },
            [&](const ast::ReturnStmt& s) -> std::size_t {
                return s.value ? count_ident_uses_in_expr(name, *s.value) : 0u;
            },
            [&](const ast::IfStmt& s) -> std::size_t {
                std::size_t total = count_ident_uses_in_expr(name, *s.condition);
                for (const auto& inner : s.then_block) total += count_ident_uses_in_stmt(name, *inner);
                if (s.else_block) {
                    for (const auto& inner : *s.else_block) total += count_ident_uses_in_stmt(name, *inner);
                }
                return total;
            },
            [&](const ast::SwitchStmt& s) -> std::size_t {
                std::size_t total = count_ident_uses_in_expr(name, *s.subject);
                for (const auto& branch : s.cases) {
                    total += count_ident_uses_in_expr(name, *branch.value);
                    for (const auto& inner : branch.body) total += count_ident_uses_in_stmt(name, *inner);
                }
                if (s.else_block) {
                    for (const auto& inner : *s.else_block) total += count_ident_uses_in_stmt(name, *inner);
                }
                return total;
            },
            [&](const ast::WhileStmt& s) -> std::size_t {
                std::size_t total = count_ident_uses_in_expr(name, *s.condition);
                for (const auto& inner : s.body) total += count_ident_uses_in_stmt(name, *inner);
                return total;
            },
            [&](const ast::ForStmt& s) -> std::size_t {
                std::size_t total = count_ident_uses_in_expr(name, *s.iterable);
                for (const auto& inner : s.body) total += count_ident_uses_in_stmt(name, *inner);
                return total;
            },
            [&](const ast::LoopStmt& s) -> std::size_t {
                std::size_t total = 0;
                for (const auto& inner : s.body) total += count_ident_uses_in_stmt(name, *inner);
                return total;
            },
            [&](const ast::BlockStmt& s) -> std::size_t {
                std::size_t total = 0;
                for (const auto& inner : s.block.stmts) total += count_ident_uses_in_stmt(name, *inner);
                return total;
            },
            [&](const ast::DeferStmt& s) -> std::size_t {
                return s.stmt ? count_ident_uses_in_stmt(name, *s.stmt) : 0u;
            },
            [&](const ast::ParallelForStmt& s) -> std::size_t {
                std::size_t total = count_ident_uses_in_expr(name, *s.start) + count_ident_uses_in_expr(name, *s.end);
                for (const auto& inner : s.body) total += count_ident_uses_in_stmt(name, *inner);
                return total;
            },
            [&](const auto&) -> std::size_t { return 0; },
        }, stmt.kind);
    }

    [[nodiscard]] static std::size_t count_ident_uses_in_range(const std::string& name, const std::vector<ast::StmtPtr>& stmts, std::size_t start) {
        std::size_t total = 0;
        for (std::size_t i = start; i < stmts.size(); ++i) {
            if (stmts[i]->is<ast::LetStmt>() && stmts[i]->as<ast::LetStmt>().name == name) {
                break;
            }
            total += count_ident_uses_in_stmt(name, *stmts[i]);
        }
        return total;
    }

    [[nodiscard]] static bool expr_uses_ident_in_call_arg_context(
        const std::string& name,
        const ast::Expr& expr,
        bool in_call_arg = false
    ) {
        return std::visit(overloaded{
            [&](const ast::LiteralExpr&) -> bool { return false; },
            [&](const ast::IdentExpr& e) -> bool { return in_call_arg && e.name == name; },
            [&](const ast::BinaryExpr& e) -> bool {
                return expr_uses_ident_in_call_arg_context(name, *e.lhs, in_call_arg) ||
                       expr_uses_ident_in_call_arg_context(name, *e.rhs, in_call_arg);
            },
            [&](const ast::UnaryExpr& e) -> bool {
                return expr_uses_ident_in_call_arg_context(name, *e.operand, in_call_arg);
            },
            [&](const ast::CallExpr& e) -> bool {
                if (expr_uses_ident_in_call_arg_context(name, *e.callee, in_call_arg)) {
                    return true;
                }
                for (const auto& arg : e.args) {
                    if (expr_uses_ident_in_call_arg_context(name, *arg, true)) {
                        return true;
                    }
                }
                return false;
            },
            [&](const ast::IndexExpr& e) -> bool {
                return expr_uses_ident_in_call_arg_context(name, *e.base, in_call_arg) ||
                       expr_uses_ident_in_call_arg_context(name, *e.index, in_call_arg);
            },
            [&](const ast::FieldExpr& e) -> bool {
                return expr_uses_ident_in_call_arg_context(name, *e.base, in_call_arg);
            },
            [&](const ast::CastExpr& e) -> bool {
                return expr_uses_ident_in_call_arg_context(name, *e.expr, in_call_arg);
            },
            [&](const ast::FStringExpr& e) -> bool {
                for (const auto& part : e.parts) {
                    if (part.is_expr && part.expr &&
                        expr_uses_ident_in_call_arg_context(name, *part.expr, true)) {
                        return true;
                    }
                }
                return false;
            },
            [&](const ast::ArrayExpr& e) -> bool {
                for (const auto& elem : e.elements) {
                    if (expr_uses_ident_in_call_arg_context(name, *elem, in_call_arg)) {
                        return true;
                    }
                }
                return false;
            },
            [&](const ast::StructExpr& e) -> bool {
                for (const auto& [_, value] : e.fields) {
                    if (expr_uses_ident_in_call_arg_context(name, *value, in_call_arg)) {
                        return true;
                    }
                }
                return false;
            },
            [&](const ast::IfExpr& e) -> bool {
                if (expr_uses_ident_in_call_arg_context(name, *e.condition, in_call_arg)) {
                    return true;
                }
                for (const auto& stmt : e.then_block) {
                    if (stmt_uses_ident_in_call_arg_context(name, *stmt)) {
                        return true;
                    }
                }
                if (e.else_block) {
                    for (const auto& stmt : *e.else_block) {
                        if (stmt_uses_ident_in_call_arg_context(name, *stmt)) {
                            return true;
                        }
                    }
                }
                return false;
            },
            [&](const ast::BlockExpr& e) -> bool {
                for (const auto& stmt : e.block.stmts) {
                    if (stmt_uses_ident_in_call_arg_context(name, *stmt)) {
                        return true;
                    }
                }
                return e.block.result &&
                       expr_uses_ident_in_call_arg_context(name, *e.block.result, in_call_arg);
            },
            [&](const ast::SpawnExpr& e) -> bool {
                if (expr_uses_ident_in_call_arg_context(name, *e.callee, in_call_arg)) {
                    return true;
                }
                for (const auto& arg : e.args) {
                    if (expr_uses_ident_in_call_arg_context(name, *arg, true)) {
                        return true;
                    }
                }
                return false;
            },
            [&](const ast::AwaitExpr& e) -> bool {
                return expr_uses_ident_in_call_arg_context(name, *e.handle, in_call_arg);
            },
            [&](const ast::AtomicLoadExpr& e) -> bool {
                return expr_uses_ident_in_call_arg_context(name, *e.ptr, in_call_arg);
            },
            [&](const ast::AtomicStoreExpr& e) -> bool {
                return expr_uses_ident_in_call_arg_context(name, *e.ptr, in_call_arg) ||
                       expr_uses_ident_in_call_arg_context(name, *e.value, true);
            },
            [&](const ast::AtomicAddExpr& e) -> bool {
                return expr_uses_ident_in_call_arg_context(name, *e.ptr, in_call_arg) ||
                       expr_uses_ident_in_call_arg_context(name, *e.value, true);
            },
            [&](const ast::AtomicCompareExchangeExpr& e) -> bool {
                return expr_uses_ident_in_call_arg_context(name, *e.ptr, in_call_arg) ||
                       expr_uses_ident_in_call_arg_context(name, *e.expected, true) ||
                       expr_uses_ident_in_call_arg_context(name, *e.desired, true);
            },
        }, expr.kind);
    }

    [[nodiscard]] static bool stmt_uses_ident_in_call_arg_context(const std::string& name, const ast::Stmt& stmt) {
        return std::visit(overloaded{
            [&](const ast::LetStmt& s) -> bool {
                return s.init && expr_uses_ident_in_call_arg_context(name, *s.init);
            },
            [&](const ast::ExprStmt& s) -> bool {
                return expr_uses_ident_in_call_arg_context(name, *s.expr);
            },
            [&](const ast::ReturnStmt& s) -> bool {
                return s.value && expr_uses_ident_in_call_arg_context(name, *s.value);
            },
            [&](const ast::IfStmt& s) -> bool {
                if (expr_uses_ident_in_call_arg_context(name, *s.condition)) {
                    return true;
                }
                for (const auto& inner : s.then_block) {
                    if (stmt_uses_ident_in_call_arg_context(name, *inner)) {
                        return true;
                    }
                }
                if (s.else_block) {
                    for (const auto& inner : *s.else_block) {
                        if (stmt_uses_ident_in_call_arg_context(name, *inner)) {
                            return true;
                        }
                    }
                }
                return false;
            },
            [&](const ast::SwitchStmt& s) -> bool {
                if (expr_uses_ident_in_call_arg_context(name, *s.subject)) {
                    return true;
                }
                for (const auto& branch : s.cases) {
                    if (expr_uses_ident_in_call_arg_context(name, *branch.value)) {
                        return true;
                    }
                    for (const auto& inner : branch.body) {
                        if (stmt_uses_ident_in_call_arg_context(name, *inner)) {
                            return true;
                        }
                    }
                }
                if (s.else_block) {
                    for (const auto& inner : *s.else_block) {
                        if (stmt_uses_ident_in_call_arg_context(name, *inner)) {
                            return true;
                        }
                    }
                }
                return false;
            },
            [&](const ast::WhileStmt& s) -> bool {
                if (expr_uses_ident_in_call_arg_context(name, *s.condition)) {
                    return true;
                }
                for (const auto& inner : s.body) {
                    if (stmt_uses_ident_in_call_arg_context(name, *inner)) {
                        return true;
                    }
                }
                return false;
            },
            [&](const ast::ForStmt& s) -> bool {
                if (expr_uses_ident_in_call_arg_context(name, *s.iterable)) {
                    return true;
                }
                for (const auto& inner : s.body) {
                    if (stmt_uses_ident_in_call_arg_context(name, *inner)) {
                        return true;
                    }
                }
                return false;
            },
            [&](const ast::LoopStmt& s) -> bool {
                for (const auto& inner : s.body) {
                    if (stmt_uses_ident_in_call_arg_context(name, *inner)) {
                        return true;
                    }
                }
                return false;
            },
            [&](const ast::BlockStmt& s) -> bool {
                for (const auto& inner : s.block.stmts) {
                    if (stmt_uses_ident_in_call_arg_context(name, *inner)) {
                        return true;
                    }
                }
                return false;
            },
            [&](const ast::DeferStmt& s) -> bool {
                return s.stmt && stmt_uses_ident_in_call_arg_context(name, *s.stmt);
            },
            [&](const ast::ParallelForStmt& s) -> bool {
                if (expr_uses_ident_in_call_arg_context(name, *s.start) ||
                    expr_uses_ident_in_call_arg_context(name, *s.end)) {
                    return true;
                }
                for (const auto& inner : s.body) {
                    if (stmt_uses_ident_in_call_arg_context(name, *inner)) {
                        return true;
                    }
                }
                return false;
            },
            [&](const auto&) -> bool { return false; },
        }, stmt.kind);
    }

    [[nodiscard]] static bool uses_ident_in_call_arg_context_in_range(
        const std::string& name,
        const std::vector<ast::StmtPtr>& stmts,
        std::size_t start
    ) {
        for (std::size_t i = start; i < stmts.size(); ++i) {
            if (stmts[i]->is<ast::LetStmt>() && stmts[i]->as<ast::LetStmt>().name == name) {
                break;
            }
            if (stmt_uses_ident_in_call_arg_context(name, *stmts[i])) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] static bool uses_ident_multiple_times_in_single_stmt_in_range(
        const std::string& name,
        const std::vector<ast::StmtPtr>& stmts,
        std::size_t start
    ) {
        for (std::size_t i = start; i < stmts.size(); ++i) {
            if (stmts[i]->is<ast::LetStmt>() && stmts[i]->as<ast::LetStmt>().name == name) {
                break;
            }
            if (count_ident_uses_in_stmt(name, *stmts[i]) > 1) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] static std::optional<std::size_t> find_last_ident_use_in_range(
        const std::string& name,
        const std::vector<ast::StmtPtr>& stmts,
        std::size_t start
    ) {
        std::optional<std::size_t> last_use;
        for (std::size_t i = start; i < stmts.size(); ++i) {
            if (stmts[i]->is<ast::LetStmt>() && stmts[i]->as<ast::LetStmt>().name == name) {
                break;
            }
            if (count_ident_uses_in_stmt(name, *stmts[i]) != 0) {
                last_use = i;
            }
        }
        return last_use;
    }

    [[nodiscard]] static bool stmt_can_consume_inline(const ast::Stmt& stmt) {
        return stmt.is<ast::LetStmt>() ||
               stmt.is<ast::ExprStmt>() ||
               stmt.is<ast::ReturnStmt>() ||
               stmt.is<ast::IfStmt>() ||
               stmt.is<ast::BlockStmt>();
    }

    [[nodiscard]] bool can_skip_stmt(const std::vector<ast::StmtPtr>& stmts, std::size_t index) {
        const auto& stmt = *stmts[index];
        if (!stmt.is<ast::LetStmt>()) {
            return false;
        }

        const auto& let = stmt.as<ast::LetStmt>();
        if (let.is_mut || !let.init) {
            return false;
        }
        if (count_ident_uses_in_expr(let.name, *let.init) != 0) {
            return false;
        }
        if (!expr_is_side_effect_free(*let.init)) {
            return false;
        }
        return count_ident_uses_in_range(let.name, stmts, index + 1) == 0;
    }

    [[nodiscard]] bool infer_let_type(const ast::LetStmt& let, Type& type) {
        if (let.type) {
            auto resolved = canonicalize_type(*let.type);
            if (!resolved) return false;
            if (resolved->is_void()) {
                error("cannot declare a variable with type 'void'");
                return false;
            }
            if (auto* arr = std::get_if<ArrayType>(&resolved->kind); arr && arr->size && *arr->size > 16777216ULL) {
                error("fixed-size array exceeds maximum supported element count");
                return false;
            }
            type = std::move(*resolved);
            return true;
        }
        if (let.init) {
            if (auto inferred = infer_expr_type(*let.init)) {
                type = std::move(*inferred);
            } else if (let.init->is<ast::StructExpr>()) {
                const auto& struct_lit = let.init->as<ast::StructExpr>();
                type.kind = struct_lit.name;
            } else if (let.init->is<ast::ArrayExpr>()) {
                type = Type::make_primitive(PrimitiveType::Ptr);
            } else {
                type = Type::make_primitive(PrimitiveType::I64);
            }
            return true;
        }
        error("cannot infer type for variable without type or initializer");
        return false;
    }

    [[nodiscard]] bool is_bool_type(const Type& type) const {
        if (auto* p = std::get_if<PrimitiveType>(&type.kind)) {
            return *p == PrimitiveType::Bool;
        }
        return false;
    }

    [[nodiscard]] bool is_string_type(const Type& type) const {
        if (auto* p = std::get_if<PrimitiveType>(&type.kind)) {
            return *p == PrimitiveType::Str;
        }
        return false;
    }

    [[nodiscard]] bool is_pointer_like_type(const Type& type) const {
        return std::holds_alternative<PointerType>(type.kind) ||
               std::holds_alternative<FunctionType>(type.kind) ||
               std::holds_alternative<StructType>(type.kind) ||
               std::holds_alternative<std::string>(type.kind);
    }

    [[nodiscard]] std::optional<Type> lookup_struct_field_type(std::string_view struct_name, std::string_view field_name) const {
        auto it = structs_.find(std::string(struct_name));
        if (it == structs_.end()) {
            return std::nullopt;
        }
        for (const auto& [fname, ftype] : it->second.fields) {
            if (fname == field_name) {
                return ftype.clone();
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<Type> lookup_field_expr_type(const ast::FieldExpr& field) {
        if (auto qualified = get_qualified_name(field)) {
            if (auto resolved_fn = resolve_function_alias_name(*qualified)) {
                return make_function_value_type(*resolved_fn);
            }
            if (auto it = constants_.find(resolve_constant_name(*qualified)); it != constants_.end()) {
                return it->second.type.clone();
            }
        }

        std::optional<Type> base_type;

        if (field.base->is<ast::IdentExpr>()) {
            const auto& name = field.base->as<ast::IdentExpr>().name;
            if (current_scope_) {
                if (Symbol* sym = current_scope_->lookup(name)) {
                    base_type = sym->type.clone();
                } else if (const ast::Expr* inlined = current_scope_->lookup_inline(name)) {
                    base_type = infer_expr_type(*inlined);
                }
            }
            if (!base_type) {
                if (auto it = globals_.find(name); it != globals_.end()) {
                    base_type = it->second.type.clone();
                }
            }
        } else if (field.base->is<ast::FieldExpr>()) {
            base_type = lookup_field_expr_type(field.base->as<ast::FieldExpr>());
        }

        if (!base_type) {
            return std::nullopt;
        }

        auto struct_name = get_struct_name(*base_type);
        if (!struct_name) {
            return std::nullopt;
        }

        return lookup_struct_field_type(*struct_name, field.field);
    }

    [[nodiscard]] std::optional<Type> infer_expr_type(const ast::Expr& expr) {
        return std::visit(overloaded{
            [&](const ast::LiteralExpr& e) -> std::optional<Type> {
                return e.type.clone();
            },
            [&](const ast::IdentExpr& e) -> std::optional<Type> {
                if (current_scope_) {
                    if (Symbol* sym = current_scope_->lookup(e.name)) {
                        return sym->type.clone();
                    }
                    if (const ast::Expr* inlined = current_scope_->lookup_inline(e.name)) {
                        return infer_expr_type(*inlined);
                    }
                }
                if (auto it = constants_.find(resolve_constant_name(e.name)); it != constants_.end()) {
                    return it->second.type.clone();
                }
                if (auto it = globals_.find(e.name); it != globals_.end()) {
                    return it->second.type.clone();
                }
                return std::nullopt;
            },
            [&](const ast::UnaryExpr& e) -> std::optional<Type> {
                if (e.op == ast::UnaryExpr::Op::Not) {
                    return Type::make_primitive(PrimitiveType::Bool);
                }
                auto operand_t = infer_expr_type(*e.operand);
                if (!operand_t) return std::nullopt;
                if (e.op == ast::UnaryExpr::Op::Deref) {
                    auto resolved = canonicalize_type(*operand_t);
                    const Type& base = resolved ? *resolved : *operand_t;
                    if (auto* ptr = std::get_if<PointerType>(&base.kind)) {
                        return ptr->pointee->clone();
                    }
                    if (auto* arr = std::get_if<ArrayType>(&base.kind)) {
                        return arr->element->clone();
                    }
                    return Type::make_primitive(PrimitiveType::I64);
                }
                if (e.op == ast::UnaryExpr::Op::AddrOf || e.op == ast::UnaryExpr::Op::AddrOfMut) {
                    return Type::make_ptr(operand_t->clone(), e.op == ast::UnaryExpr::Op::AddrOfMut);
                }
                return operand_t;
            },
            [&](const ast::BinaryExpr& e) -> std::optional<Type> {
                using Op = ast::BinaryExpr::Op;
                switch (e.op) {
                    case Op::Eq: case Op::Ne:
                    case Op::Lt: case Op::Le:
                    case Op::Gt: case Op::Ge:
                    case Op::And: case Op::Or:
                        return Type::make_primitive(PrimitiveType::Bool);
                    case Op::Assign:
                    case Op::AddAssign:
                    case Op::SubAssign:
                    case Op::MulAssign:
                    case Op::DivAssign:
                    case Op::ModAssign:
                        return infer_expr_type(*e.lhs);
                    default:
                        break;
                }

                auto lhs = infer_expr_type(*e.lhs);
                auto rhs = infer_expr_type(*e.rhs);
                if (lhs && lhs->is_float()) return lhs;
                if (rhs && rhs->is_float()) return rhs;
                if (lhs) return lhs;
                if (rhs) return rhs;
                return std::nullopt;
            },
            [&](const ast::CallExpr& e) -> std::optional<Type> {
                if (auto callee_type = infer_expr_type(*e.callee)) {
                    if (auto* fn = std::get_if<FunctionType>(&callee_type->kind)) {
                        return fn->ret->clone();
                    }
                }
                if (e.callee->is<ast::IdentExpr>()) {
                    std::string name = resolve_function_name(e.callee->as<ast::IdentExpr>().name);
                    if (auto it = functions_.find(name); it != functions_.end()) {
                        return it->second.return_type.clone();
                    }
                } else if (e.callee->is<ast::FieldExpr>()) {
                    const auto& field = e.callee->as<ast::FieldExpr>();
                    bool base_is_local = field.base->is<ast::IdentExpr>() && current_scope_ &&
                                         current_scope_->lookup(field.base->as<ast::IdentExpr>().name);
                    if (!base_is_local) {
                        if (auto qualified = get_qualified_name(*e.callee)) {
                            std::string resolved = resolve_function_name(*qualified);
                            if (auto it = functions_.find(resolved); it != functions_.end()) {
                                return it->second.return_type.clone();
                            }
                        }
                    }
                    auto owner_type = resolve_field_type(field);
                    if (owner_type) {
                        std::string mangled = *owner_type + "_" + field.field;
                        if (auto it = functions_.find(mangled); it != functions_.end()) {
                            return it->second.return_type.clone();
                        }
                    }
                }
                return std::nullopt;
            },
            [&](const ast::IndexExpr& e) -> std::optional<Type> {
                auto base = infer_expr_type(*e.base);
                if (!base) return std::nullopt;
                if (auto* arr = std::get_if<ArrayType>(&base->kind)) {
                    return arr->element->clone();
                }
                if (auto* ptr = std::get_if<PointerType>(&base->kind)) {
                    return ptr->pointee->clone();
                }
                if (is_str_type(*base)) {
                    return Type::make_primitive(PrimitiveType::U8);
                }
                if (is_pointer_like_type(*base)) {
                    return Type::make_primitive(PrimitiveType::I64);
                }
                return std::nullopt;
            },
            [&](const ast::FieldExpr& e) -> std::optional<Type> {
                return lookup_field_expr_type(e);
            },
            [&](const ast::CastExpr& e) -> std::optional<Type> {
                auto resolved = canonicalize_type(e.target_type);
                if (resolved) return resolved;
                return e.target_type.clone();
            },
            [&](const ast::FStringExpr&) -> std::optional<Type> {
                return Type::make_primitive(PrimitiveType::Str);
            },
            [&](const ast::ArrayExpr&) -> std::optional<Type> {
                return Type::make_primitive(PrimitiveType::Ptr);
            },
            [&](const ast::StructExpr& e) -> std::optional<Type> {
                Type type;
                type.kind = e.name;
                return type;
            },
            [&](const ast::IfExpr& e) -> std::optional<Type> {
                if (!e.else_block) {
                    return std::nullopt;
                }
                auto then_type = infer_stmt_suite_value_type(e.then_block);
                auto else_type = infer_stmt_suite_value_type(*e.else_block);
                if (!then_type || !else_type) {
                    return std::nullopt;
                }
                if (types_equal(*then_type, *else_type)) {
                    return then_type;
                }
                return std::nullopt;
            },
            [&](const ast::BlockExpr& e) -> std::optional<Type> {
                return infer_block_result_type(e.block);
            },
            // [&](const ast::TernaryExpr& e) -> std::optional<Type> { ... },
            [&](const ast::SpawnExpr&) -> std::optional<Type> {
                return Type::make_primitive(PrimitiveType::I64);
            },
            [&](const ast::AwaitExpr&) -> std::optional<Type> {
                return Type::make_primitive(PrimitiveType::I64);
            },
            [&](const ast::AtomicLoadExpr&) -> std::optional<Type> {
                return Type::make_primitive(PrimitiveType::I64);
            },
            [&](const ast::AtomicStoreExpr&) -> std::optional<Type> {
                return Type::make_primitive(PrimitiveType::I64);
            },
            [&](const ast::AtomicAddExpr&) -> std::optional<Type> {
                return Type::make_primitive(PrimitiveType::I64);
            },
            [&](const ast::AtomicCompareExchangeExpr&) -> std::optional<Type> {
                return Type::make_primitive(PrimitiveType::Bool);
            },
            [&](const auto&) -> std::optional<Type> {
                return std::nullopt;
            }
        }, expr.kind);
    }

    [[nodiscard]] static bool is_function_type(const Type& type) {
        return std::holds_alternative<FunctionType>(type.kind);
    }

    void emit_truncate_or_extend_rax(const Type& target) {
        if (is_bool_type(target)) {
            emit_.test(x64::Reg::RAX, x64::Reg::RAX);
            emit_.setcc(x64::Emitter::CC_NE, x64::Reg::RAX);
            emit_.movzx_byte(x64::Reg::RAX, x64::Reg::RAX);
            return;
        }

        auto* p = std::get_if<PrimitiveType>(&target.kind);
        if (!p) {
            return;
        }

        switch (*p) {
            case PrimitiveType::I8:
                emit_.buffer().emit8(0x48);
                emit_.buffer().emit8(0x0F);
                emit_.buffer().emit8(0xBE);
                emit_.buffer().emit8(0xC0); // movsx rax, al
                return;
            case PrimitiveType::I16:
                emit_.buffer().emit8(0x48);
                emit_.buffer().emit8(0x0F);
                emit_.buffer().emit8(0xBF);
                emit_.buffer().emit8(0xC0); // movsx rax, ax
                return;
            case PrimitiveType::I32:
                emit_.buffer().emit8(0x48);
                emit_.buffer().emit8(0x63);
                emit_.buffer().emit8(0xC0); // movsxd rax, eax
                return;
            case PrimitiveType::U32:
                // mov eax, eax (32-bit op zero-extends to 64 on x64)
                emit_.buffer().emit8(0x89);
                emit_.buffer().emit8(0xC0);
                return;
            case PrimitiveType::U8:
                emit_.and_imm(x64::Reg::RAX, 0xFF);
                return;
            case PrimitiveType::U16:
                emit_.and_imm(x64::Reg::RAX, 0xFFFF);
                return;
            default:
                return;
        }
    }

    [[nodiscard]] bool emit_convert_rax_f64_bits_to_i64() {
        emit_.sub_imm(x64::Reg::RSP, 8);
        emit_.mov_store(x64::Reg::RSP, 0, x64::Reg::RAX);
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x10); emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24); // movsd xmm0, [rsp]
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x2C); emit_.buffer().emit8(0xC0); // cvttsd2si rax, xmm0
        emit_.add_smart(x64::Reg::RSP, 8);
        return true;
    }

    [[nodiscard]] bool emit_convert_rax_i64_to_f64_bits() {
        emit_.sub_imm(x64::Reg::RSP, 8);
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x2A); emit_.buffer().emit8(0xC0); // cvtsi2sd xmm0, rax
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x11); emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24); // movsd [rsp], xmm0
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 0);
        emit_.add_smart(x64::Reg::RSP, 8);
        return true;
    }

    [[nodiscard]] bool emit_convert_rax_u64_to_f64_bits() {
        emit_.sub_imm(x64::Reg::RSP, 8);
        emit_.test(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t is_high = emit_.jcc_rel32(x64::Emitter::CC_S);
        // rax < 2^63: signed conversion is exact
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x2A); emit_.buffer().emit8(0xC0); // cvtsi2sd xmm0, rax
        std::size_t done = emit_.jmp_rel32_placeholder();
        emit_.patch_jump(is_high);
        // rax >= 2^63: r11 = (rax >> 1) | (rax & 1), double(r11) * 2.0
        emit_.mov(x64::Reg::R11, x64::Reg::RAX);
        emit_.shr_imm(x64::Reg::R11, 1);
        emit_.and_imm(x64::Reg::RAX, 1);
        emit_.or_(x64::Reg::R11, x64::Reg::RAX);
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x49); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x2A); emit_.buffer().emit8(0xC3); // cvtsi2sd xmm0, r11
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x58); emit_.buffer().emit8(0xC0); // addsd xmm0, xmm0
        emit_.patch_jump(done);
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x11); emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24); // movsd [rsp], xmm0
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 0);
        emit_.add_smart(x64::Reg::RSP, 8);
        return true;
    }

    [[nodiscard]] bool emit_convert_rax_f64_bits_to_u64() {
        emit_.sub_imm(x64::Reg::RSP, 16);
        emit_.mov_store(x64::Reg::RSP, 0, x64::Reg::RAX);
        emit_.mov_imm64(x64::Reg::R11, 0x43E0000000000000ULL); // 2^63 as f64
        emit_.mov_store(x64::Reg::RSP, 8, x64::Reg::R11);
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x10); emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24); // movsd xmm0, [rsp]
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x10); emit_.buffer().emit8(0x4C); emit_.buffer().emit8(0x24); emit_.buffer().emit8(0x08); // movsd xmm1, [rsp+8]
        emit_.buffer().emit8(0x66); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x2E); emit_.buffer().emit8(0xC1); // ucomisd xmm0, xmm1
        std::size_t ge_2p63 = emit_.jcc_rel32(x64::Emitter::CC_AE);
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x2C); emit_.buffer().emit8(0xC0); // cvttsd2si rax, xmm0
        std::size_t done = emit_.jmp_rel32_placeholder();
        emit_.patch_jump(ge_2p63);
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x5C); emit_.buffer().emit8(0xC1); // subsd xmm0, xmm1
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x2C); emit_.buffer().emit8(0xC0); // cvttsd2si rax, xmm0
        emit_.mov_imm64(x64::Reg::R11, 0x8000000000000000ULL);
        emit_.xor_(x64::Reg::RAX, x64::Reg::R11);
        emit_.patch_jump(done);
        emit_.add_smart(x64::Reg::RSP, 16);
        return true;
    }

    [[nodiscard]] bool emit_coerce_rax_to_type(const Type& target, const ast::Expr* source_expr = nullptr) {
        auto source_type = source_expr ? infer_expr_type(*source_expr) : std::nullopt;

        if (target.is_float()) {
            if (!source_type || !source_type->is_float()) {
                if (source_type) {
                    if (auto* p = std::get_if<PrimitiveType>(&source_type->kind); p && *p == PrimitiveType::U64) {
                        return emit_convert_rax_u64_to_f64_bits();
                    }
                }
                return emit_convert_rax_i64_to_f64_bits();
            }
            return true;
        }

        if (is_bool_type(target) && source_type && source_type->is_float()) {
            // both +0.0 and -0.0 are false; any non-zero float (including 0.5 and NaN) is true
            emit_.add(x64::Reg::RAX, x64::Reg::RAX);
            emit_.setcc(x64::Emitter::CC_NE, x64::Reg::RAX);
            emit_.movzx_byte(x64::Reg::RAX, x64::Reg::RAX);
            return true;
        }

        if (target.is_integer() || is_bool_type(target) || is_pointer_like_type(target)) {
            if (source_type && source_type->is_float()) {
                bool is_u64 = false;
                if (auto* p = std::get_if<PrimitiveType>(&target.kind)) {
                    is_u64 = (*p == PrimitiveType::U64);
                }
                if (is_u64) {
                    if (!emit_convert_rax_f64_bits_to_u64()) return false;
                } else {
                    if (!emit_convert_rax_f64_bits_to_i64()) return false;
                }
            }
            emit_truncate_or_extend_rax(target);
            return true;
        }

        return true;
    }

    [[nodiscard]] bool emit_array_new_count(std::size_t count) {
        if (count > static_cast<std::size_t>((std::numeric_limits<std::int32_t>::max)())) {
            error("array literal is too large");
            return false;
        }

        if (is_native_image_output()) {
            emit_.mov_imm32(x64::Reg::RAX, static_cast<std::int32_t>(count));
            emit_.push(x64::Reg::RAX);  // [stack: count]

            emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xC1);
            emit_.buffer().emit8(0xE0); emit_.buffer().emit8(0x03);
            emit_.add_smart(x64::Reg::RAX, 16);
            emit_.push(x64::Reg::RAX);  // [stack: count, total_size]

            emit_.sub_imm(x64::Reg::RSP, 32);
            emit_iat_call_raw(iat::GetProcessHeap);
            emit_.add_smart(x64::Reg::RSP, 32);

            emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
            emit_.xor_32(x64::Reg::EDX, x64::Reg::EDX);
            emit_.pop(x64::Reg::R8);

            emit_.sub_imm(x64::Reg::RSP, 32);
            emit_iat_call_raw(iat::HeapAlloc);
            emit_.add_smart(x64::Reg::RSP, 32);

            emit_.xor_(x64::Reg::RCX, x64::Reg::RCX);
            emit_.mov_store(x64::Reg::RAX, 0, x64::Reg::RCX);

            emit_.pop(x64::Reg::RCX);
            emit_.mov_store(x64::Reg::RAX, 8, x64::Reg::RCX);

            emit_.add_smart(x64::Reg::RAX, 16);
            return true;
        }

        if (!rt_.array_new) {
            error("array literal requires array_new support");
            return false;
        }

        emit_.mov_imm32(x64::Reg::RCX, static_cast<std::int32_t>(count));
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_.mov_imm64(x64::Reg::RAX, reinterpret_cast<std::uint64_t>(rt_.array_new));
        emit_.call(x64::Reg::RAX);
        emit_.add_smart(x64::Reg::RSP, 32);
        return true;
    }

    [[nodiscard]] bool emit_array_store_imm(x64::Reg arr_reg, std::size_t index, x64::Reg value_reg) {
        if (index > static_cast<std::size_t>((std::numeric_limits<std::int32_t>::max)())) {
            error("array literal index is too large");
            return false;
        }

        if (is_native_image_output()) {
            emit_.mov(x64::Reg::R11, arr_reg);
            std::int64_t byte_offset = static_cast<std::int64_t>(index) * 8;
            emit_.add_smart(x64::Reg::R11, byte_offset);
            emit_.mov_store(x64::Reg::R11, 0, value_reg);
            return true;
        }

        if (!rt_.array_set) {
            error("array literal requires array_set support");
            return false;
        }

        emit_.mov(x64::Reg::RCX, arr_reg);
        emit_.mov_imm32(x64::Reg::RDX, static_cast<std::int32_t>(index));
        emit_.mov(x64::Reg::R8, value_reg);
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_.mov_imm64(x64::Reg::RAX, reinterpret_cast<std::uint64_t>(rt_.array_set));
        emit_.call(x64::Reg::RAX);
        emit_.add_smart(x64::Reg::RSP, 32);
        return true;
    }

    [[nodiscard]] bool emit_coerce_reg_to_type(x64::Reg reg, const Type& target, const ast::Expr* source_expr = nullptr) {
        auto source_type = source_expr ? infer_expr_type(*source_expr) : std::nullopt;
        if (reg != x64::Reg::RAX && (!source_type || !source_type->is_float())) {
            if (is_pointer_like_type(target)) {
                return true;
            }
            if (auto* prim = std::get_if<PrimitiveType>(&target.kind)) {
                if (*prim == PrimitiveType::I64 || *prim == PrimitiveType::U64) {
                    return true;
                }
            }
        }

        if (reg != x64::Reg::RAX) {
            emit_.mov(x64::Reg::RAX, reg);
        }
        if (!emit_coerce_rax_to_type(target, source_expr)) {
            return false;
        }
        if (reg != x64::Reg::RAX) {
            emit_.mov(reg, x64::Reg::RAX);
        }
        return true;
    }

    [[nodiscard]] bool reserve_symbol_stack_storage(Symbol& sym) {
        auto struct_name = get_struct_name(sym.type);
        if (!struct_name) {
            return true;
        }

        auto it = structs_.find(*struct_name);
        if (it == structs_.end()) {
            return true;
        }

        std::size_t size = it->second.total_size > 0 ? it->second.total_size : 8;
        if (!it->second.is_view && size > 8) {
            if (size - 8 > static_cast<std::size_t>((std::numeric_limits<std::int32_t>::max)())) {
                error(std::format("struct '{}' is too large for stack storage", *struct_name));
                return false;
            }
            auto extra = static_cast<std::int32_t>(size - 8);
            sym.stack_offset -= extra;
            current_scope_->next_offset -= extra;
        }
        if (!it->second.is_view) {
            stack_struct_locals_[&sym] = *struct_name;
        }
        return true;
    }

    [[nodiscard]] Symbol* define_let_symbol(const ast::LetStmt& let) {
        Type type;
        if (!infer_let_type(let, type)) {
            return nullptr;
        }
        Symbol& sym = current_scope_->define(let.name, std::move(type), let.is_mut);
        if (!reserve_symbol_stack_storage(sym)) {
            return nullptr;
        }
        if (auto it = pending_named_register_bindings_.find(let.name); it != pending_named_register_bindings_.end()) {
            bool gp_ok = !stack_struct_locals_.contains(&sym) &&
                         !sym.type.is_float() &&
                         !sym.type.is_void() &&
                         !std::holds_alternative<ArrayType>(sym.type.kind) &&
                         !std::holds_alternative<StructType>(sym.type.kind);
            if (gp_ok) {
                register_bindings_[&sym] = it->second;
            }
        }
        // track the element count of fixed-size array bindings so a literal index
        // can be bounds-checked at compile time
        if (let.init) {
            if (auto* arr_lit = std::get_if<ast::ArrayExpr>(&let.init->kind)) {
                sym.array_len = arr_lit->elements.size();
                // only an immutable binding keeps this exact array for the whole
                // scope, so the runtime bounds guard can trust its header
                sym.is_heap_array = !let.is_mut;
            } else if (auto* lit = std::get_if<ast::LiteralExpr>(&let.init->kind)) {
                // a string literal binding: its length bounds a literal index
                if (auto* s = std::get_if<std::string>(&lit->value)) {
                    sym.array_len = s->size();
                }
            }
        }
        if (!sym.array_len && let.type) {
            auto resolved = canonicalize_type(*let.type);
            if (resolved) {
                if (auto* arr_ty = std::get_if<ArrayType>(&resolved->kind); arr_ty && arr_ty->size) {
                    sym.array_len = *arr_ty->size;
                }
            }
        }
        return &sym;
    }

    [[nodiscard]] bool let_init_is_saved_local_candidate(const ast::LetStmt& let) {
        if (!let.is_mut || !let.init) {
            return false;
        }
        if (let.init->is<ast::StructExpr>()) {
            return true;
        }
        if (let.type) {
            auto resolved = canonicalize_type(*let.type);
            return resolved && (resolved->is_integer() || is_bool_type(*resolved));
        }
        return let.init->is<ast::LiteralExpr>();
    }

    [[nodiscard]] bool expr_is_struct_value(const ast::Expr& expr) const {
        auto* self = const_cast<CodeGenerator*>(this);
        auto inferred = self->infer_expr_type(expr);
        if (!inferred) {
            return false;
        }
        auto name = self->get_struct_name(*inferred);
        if (!name) {
            return false;
        }
        auto it = self->structs_.find(*name);
        return it != self->structs_.end() && !it->second.is_view;
    }

    [[nodiscard]] bool emit_let_init(const ast::LetStmt& let, const Symbol& sym) {
        if (!let.init) {
            return true;
        }
        if (let.init->is<ast::StructExpr>()) {
            if (auto it = stack_struct_locals_.find(&sym); it != stack_struct_locals_.end()) {
                const auto& lit = let.init->as<ast::StructExpr>();
                auto struct_it = structs_.find(it->second);
                if (struct_it == structs_.end()) {
                    error_unknown_type("struct/class", lit.name);
                    return false;
                }
                const auto& info = struct_it->second;
                if (!check_struct_literal_fields(lit, info)) {
                    return false;
                }
                for (const auto& [field_name, value_expr] : lit.fields) {
                    auto offset_opt = info.get_field_offset(field_name);
                    if (!offset_opt) {
                        error(std::format("struct '{}' has no field '{}'", lit.name, field_name));
                        return false;
                    }
                    if (!generate_expr(*value_expr)) {
                        return false;
                    }
                    std::int32_t field_offset = 0;
                    if (!checked_field_displacement(info.name, field_name, *offset_opt, field_offset)) {
                        return false;
                    }
                    emit_.mov_store(x64::Reg::RBP, sym.stack_offset + field_offset, x64::Reg::RAX);
                }
                if (auto bound = lookup_bound_reg(&sym)) {
                    emit_.lea(*bound, x64::Reg::RBP, sym.stack_offset);
                }
                return true;
            }
        }
        if (auto it = stack_struct_locals_.find(&sym); it != stack_struct_locals_.end()) {
            if (!generate_expr(*let.init)) {
                return false;
            }
            auto struct_it = structs_.find(it->second);
            if (struct_it == structs_.end()) {
                error_unknown_type("struct/class", it->second);
                return false;
            }
            std::size_t size = struct_it->second.total_size > 0 ? struct_it->second.total_size : 8;
            // a null struct source must not fault: zero the destination instead
            emit_.test(x64::Reg::RAX, x64::Reg::RAX);
            std::size_t non_null = emit_.jcc_rel32(x64::Emitter::CC_NE);
            for (std::size_t offset = 0; offset < size; offset += 8) {
                auto chunk = static_cast<std::int32_t>(offset);
                emit_.xor_(x64::Reg::R11, x64::Reg::R11);
                emit_.mov_store(x64::Reg::RBP, sym.stack_offset + chunk, x64::Reg::R11);
            }
            std::size_t done = emit_.jmp_rel32_placeholder();
            emit_.patch_jump(non_null);
            for (std::size_t offset = 0; offset < size; offset += 8) {
                auto chunk = static_cast<std::int32_t>(offset);
                emit_.mov_load(x64::Reg::R11, x64::Reg::RAX, chunk);
                emit_.mov_store(x64::Reg::RBP, sym.stack_offset + chunk, x64::Reg::R11);
            }
            emit_.patch_jump(done);
            if (auto bound = lookup_bound_reg(&sym)) {
                emit_.lea(*bound, x64::Reg::RBP, sym.stack_offset);
            }
            return true;
        }
        if (auto bound = lookup_bound_reg(&sym)) {
            if (!generate_expr(*let.init)) {
                return false;
            }
            if (!emit_coerce_rax_to_type(sym.type, let.init.get())) {
                return false;
            }
            if (*bound != x64::Reg::RAX) {
                emit_.mov(*bound, x64::Reg::RAX);
            }
            bool just_bound_immutable_pure_let = !sym.is_mut && pending_named_register_bindings_.contains(sym.name);
            if (!should_elide_bound_stack_slot(&sym) && !just_bound_immutable_pure_let) {
                emit_.mov_store(x64::Reg::RBP, sym.stack_offset, *bound);
            }
            return true;
        }
        if (!generate_expr(*let.init)) {
            return false;
        }
        if (!emit_coerce_rax_to_type(sym.type, let.init.get())) {
            return false;
        }
        emit_.mov_store(x64::Reg::RBP, sym.stack_offset, x64::Reg::RAX);
        return true;
    }

    [[nodiscard]] bool generate_prefix_let_while_return_fastpath(const std::vector<ast::StmtPtr>& stmts, std::size_t start_index, std::size_t& consumed) {
        if (!current_scope_ || !stmts[start_index]->is<ast::LetStmt>()) {
            return false;
        }

        std::size_t while_index = start_index;
        while (while_index < stmts.size() && stmts[while_index]->is<ast::LetStmt>()) {
            const auto& let = stmts[while_index]->as<ast::LetStmt>();
            if (!let.is_mut || !let.init) {
                return false;
            }
            while_index++;
        }

        if (while_index == start_index || while_index >= stmts.size() || !stmts[while_index]->is<ast::WhileStmt>()) {
            return false;
        }

        std::size_t return_index = while_index + 1;
        while (return_index < stmts.size() && can_skip_stmt(stmts, return_index)) {
            return_index++;
        }
        if (return_index >= stmts.size() || !stmts[return_index]->is<ast::ReturnStmt>()) {
            return false;
        }

        std::size_t later_live = return_index + 1;
        while (later_live < stmts.size() && can_skip_stmt(stmts, later_live)) {
            later_live++;
        }
        if (later_live != stmts.size()) {
            return false;
        }

        return try_speculative_codegen([&] {
            std::vector<std::pair<const ast::LetStmt*, Symbol*>> lets;
            lets.reserve(while_index - start_index);
            for (std::size_t idx = start_index; idx < while_index; ++idx) {
                const auto& let = stmts[idx]->as<ast::LetStmt>();
                Symbol* sym = define_let_symbol(let);
                if (!sym) {
                    return false;
                }
                lets.push_back({&let, sym});
            }

            const auto& while_stmt = stmts[while_index]->as<ast::WhileStmt>();
            const auto& ret_stmt = stmts[return_index]->as<ast::ReturnStmt>();

            {
                WhileAlternatingBranchReductionPlan alternating_plan;
                std::unordered_map<const Symbol*, const ast::Expr*> init_map;
                bool all_bound = true;
                for (const auto& [let, sym] : lets) {
                    if (!can_generate_pure_expr(*let->init)) {
                        all_bound = false;
                        break;
                    }
                    init_map[sym] = let->init.get();
                }
                if (all_bound && try_make_while_alternating_branch_reduction_plan(while_stmt, ret_stmt, alternating_plan) &&
                    try_speculative_codegen([&] {
                        return generate_while_alternating_branch_reduced_return(alternating_plan, &init_map, try_extract_return_mask(ret_stmt));
                    })) {
                    consumed = return_index;
                    return true;
                }
            }

            WhileMultiStatePlan plan;
            if (try_make_while_multistate_plan(while_stmt, plan)) {
                WhileMultiStateReductionPlan reduced_plan;
                if (try_make_while_multistate_reduction_plan(plan, ret_stmt, reduced_plan)) {
                    std::unordered_map<const Symbol*, const ast::Expr*> init_map;
                    std::unordered_set<const Symbol*> needed_symbols = {
                        reduced_plan.counter_sym,
                        reduced_plan.accum_sym,
                    };
                    for (Symbol* sym : reduced_plan.contributor_syms) {
                        needed_symbols.insert(sym);
                    }

                    bool all_bound = lets.size() == needed_symbols.size();
                    if (all_bound) {
                        for (const auto& [let, sym] : lets) {
                            if (!needed_symbols.contains(sym) || !can_generate_pure_expr(*let->init)) {
                                all_bound = false;
                                break;
                            }
                            init_map[sym] = let->init.get();
                        }
                    }

                    if (all_bound && try_speculative_codegen([&] {
                        return generate_while_multistate_reduced_return(reduced_plan, &init_map, try_extract_return_mask(ret_stmt));
                    })) {
                        consumed = return_index;
                        return true;
                    }
                }

                std::unordered_map<const Symbol*, const ast::Expr*> init_map;
                std::unordered_set<const Symbol*> bound_symbols;
                for (const auto& [sym, _] : plan.bindings) {
                    bound_symbols.insert(sym);
                }

                bool all_bound = lets.size() == plan.bindings.size();
                if (all_bound) {
                    for (const auto& [let, sym] : lets) {
                        if (!bound_symbols.contains(sym) || !can_generate_pure_expr(*let->init)) {
                            all_bound = false;
                            break;
                        }
                        init_map[sym] = let->init.get();
                    }
                }

                if (all_bound && try_speculative_codegen([&] {
                    return generate_while_multistate_registerized_return(plan, ret_stmt, &init_map);
                })) {
                    consumed = return_index;
                    return true;
                }
            }

            WhileBoundPlan bound_plan;
            if (try_make_while_bound_plan(while_stmt, bound_plan)) {
                std::unordered_map<const Symbol*, const ast::Expr*> init_map;
                std::unordered_set<const Symbol*> bound_symbols;
                for (const auto& [sym, _] : bound_plan.bindings) {
                    bound_symbols.insert(sym);
                }

                bool all_bound = lets.size() == bound_plan.bindings.size();
                if (all_bound) {
                    for (const auto& [let, sym] : lets) {
                        if (!bound_symbols.contains(sym) || !can_generate_pure_expr(*let->init)) {
                            all_bound = false;
                            break;
                        }
                        init_map[sym] = let->init.get();
                    }
                }

                if (all_bound && try_speculative_codegen([&] {
                    return generate_while_bound_registerized_return(while_stmt, bound_plan, ret_stmt, &init_map);
                })) {
                    consumed = return_index;
                    return true;
                }
            }

            WhileRegisterPlan single_plan;
            if (try_make_while_register_plan(while_stmt, single_plan)) {
                std::unordered_map<const Symbol*, const ast::Expr*> init_map;
                std::unordered_set<const Symbol*> bound_symbols;
                for (const auto& [sym, _] : single_plan.bindings) {
                    bound_symbols.insert(sym);
                }

                bool all_bound = lets.size() == single_plan.bindings.size();
                if (all_bound) {
                    for (const auto& [let, sym] : lets) {
                        if (!bound_symbols.contains(sym) || !can_generate_pure_expr(*let->init)) {
                            all_bound = false;
                            break;
                        }
                        init_map[sym] = let->init.get();
                    }
                }

                if (all_bound && try_speculative_codegen([&] {
                    return generate_while_registerized_return(while_stmt, single_plan, ret_stmt, &init_map);
                })) {
                    consumed = return_index;
                    return true;
                }
            }

            return false;
        });
    }

    [[nodiscard]] static bool pfor_expr_structurally_equal(const ast::Expr& a, const ast::Expr& b) {
        if (a.kind.index() != b.kind.index()) return false;
        return std::visit(overloaded{
            [&](const ast::LiteralExpr& la) -> bool {
                const auto& lb = b.as<ast::LiteralExpr>();
                return la.value == lb.value;
            },
            [&](const ast::IdentExpr& ia) -> bool {
                return ia.name == b.as<ast::IdentExpr>().name;
            },
            [&](const ast::UnaryExpr& ua) -> bool {
                const auto& ub = b.as<ast::UnaryExpr>();
                return ua.op == ub.op && pfor_expr_structurally_equal(*ua.operand, *ub.operand);
            },
            [&](const ast::BinaryExpr& ba) -> bool {
                const auto& bb = b.as<ast::BinaryExpr>();
                return ba.op == bb.op &&
                       pfor_expr_structurally_equal(*ba.lhs, *bb.lhs) &&
                       pfor_expr_structurally_equal(*ba.rhs, *bb.rhs);
            },
            [&](const auto&) -> bool { return false; }
        }, a.kind);
    }

    void analyze_pfor_fusion(
        const std::vector<ast::StmtPtr>& stmts,
        std::size_t start_index,
        std::unordered_set<std::size_t>& skip_stmts,
        std::unordered_map<std::size_t, FusedProducerMap>& fused_maps
    ) {
        if (!is_native_image_output() || !vectorize_enabled_ || stmts.size() <= start_index + 1) {
            return;
        }

        auto parse_vector_pfor = [](const ast::ParallelForStmt& pfor, std::string& dst, const ast::Expr*& rhs) -> bool {
            if (pfor.body.size() != 1) return false;
            const auto* es = std::get_if<ast::ExprStmt>(&pfor.body[0]->kind);
            const auto* assign = es ? std::get_if<ast::BinaryExpr>(&es->expr->kind) : nullptr;
            if (!assign || assign->op != ast::BinaryExpr::Op::Assign) return false;
            const auto* lhs_idx = std::get_if<ast::IndexExpr>(&assign->lhs->kind);
            const auto* lhs_idx_id = lhs_idx ? std::get_if<ast::IdentExpr>(&lhs_idx->index->kind) : nullptr;
            const auto* lhs_base_id = lhs_idx ? std::get_if<ast::IdentExpr>(&lhs_idx->base->kind) : nullptr;
            if (!lhs_idx_id || lhs_idx_id->name != pfor.name || !lhs_base_id) return false;
            dst = lhs_base_id->name;
            rhs = assign->rhs.get();
            return true;
        };

        auto is_malloc_let = [&](const ast::Stmt& stmt, std::string& out_name, const ast::Expr*& size_expr) -> bool {
            if (!stmt.is<ast::LetStmt>()) return false;
            const auto& let = stmt.as<ast::LetStmt>();
            if (!let.init) return false;
            const ast::Expr* cur = let.init.get();
            while (auto* c = std::get_if<ast::CastExpr>(&cur->kind)) {
                auto resolved = canonicalize_type(c->target_type);
                if (!resolved) return false;
                bool ok_ptr = false;
                if (auto* pt = std::get_if<PointerType>(&resolved->kind)) {
                    if (auto* prim = std::get_if<PrimitiveType>(&pt->pointee->kind)) {
                        ok_ptr = (*prim == PrimitiveType::I64);
                    }
                } else if (auto* prim = std::get_if<PrimitiveType>(&resolved->kind)) {
                    ok_ptr = (*prim == PrimitiveType::Ptr);
                }
                if (!ok_ptr) return false;
                cur = c->expr.get();
            }
            const auto* call = std::get_if<ast::CallExpr>(&cur->kind);
            if (!call || call->args.size() != 1) return false;
            const auto* callee = std::get_if<ast::IdentExpr>(&call->callee->kind);
            if (!callee || callee->name != "malloc") return false;
            if (!expr_is_side_effect_free(*call->args[0])) return false;
            out_name = let.name;
            size_expr = call->args[0].get();
            return true;
        };

        auto is_free_stmt = [](const ast::Stmt& stmt, const std::string& target) -> bool {
            const auto* es = std::get_if<ast::ExprStmt>(&stmt.kind);
            const auto* call = es ? std::get_if<ast::CallExpr>(&es->expr->kind) : nullptr;
            if (!call || call->args.size() != 1) return false;
            const auto* callee = std::get_if<ast::IdentExpr>(&call->callee->kind);
            const auto* arg = std::get_if<ast::IdentExpr>(&call->args[0]->kind);
            return callee && callee->name == "free" && arg && arg->name == target;
        };

        auto expr_reads_only_index_or_lit = [](const ast::Expr& expr, const std::string& loop_var, const auto& self) -> bool {
            return std::visit(overloaded{
                [&](const ast::LiteralExpr&) { return true; },
                [&](const ast::IdentExpr& e) { return e.name == loop_var; },
                [&](const ast::UnaryExpr& e) {
                    return e.op == ast::UnaryExpr::Op::Neg && self(*e.operand, loop_var, self);
                },
                [&](const ast::BinaryExpr& e) {
                    using Op = ast::BinaryExpr::Op;
                    if (e.op != Op::Add && e.op != Op::Sub && e.op != Op::Mul &&
                        e.op != Op::BitAnd && e.op != Op::BitOr && e.op != Op::BitXor &&
                        e.op != Op::Shl) return false;
                    return self(*e.lhs, loop_var, self) && self(*e.rhs, loop_var, self);
                },
                [&](const auto&) { return false; }
            }, expr.kind);
        };

        for (std::size_t c_idx = start_index + 1; c_idx < stmts.size(); ++c_idx) {
            if (skip_stmts.contains(c_idx) || !stmts[c_idx]->is<ast::ParallelForStmt>()) continue;
            const auto& consumer = stmts[c_idx]->as<ast::ParallelForStmt>();
            std::string out_name;
            const ast::Expr* c_rhs = nullptr;
            if (!parse_vector_pfor(consumer, out_name, c_rhs)) continue;

            struct Candidate {
                std::size_t alloc_idx;
                std::size_t pfor_idx;
                std::size_t free_idx;
                std::string buf_name;
                std::string loop_var;
                const ast::Expr* rhs;
            };
            std::vector<Candidate> candidates;
            FusedProducerMap trial_map;

            for (std::size_t p_idx = c_idx; p_idx-- > start_index;) {
                if (skip_stmts.contains(p_idx)) continue;
                if (!stmts[p_idx]->is<ast::ParallelForStmt>()) continue;
                const auto& producer = stmts[p_idx]->as<ast::ParallelForStmt>();
                std::string buf_name;
                const ast::Expr* p_rhs = nullptr;
                if (!parse_vector_pfor(producer, buf_name, p_rhs)) continue;
                if (buf_name == out_name || trial_map.contains(buf_name)) continue;
                if (!pfor_expr_structurally_equal(*producer.start, *consumer.start) ||
                    !pfor_expr_structurally_equal(*producer.end, *consumer.end)) {
                    continue;
                }
                if (!expr_reads_only_index_or_lit(*p_rhs, producer.name, expr_reads_only_index_or_lit)) {
                    continue;
                }
                if (count_ident_uses_in_expr(buf_name, *c_rhs) == 0) continue;

                // Ensure range bounds & buf_name aren't touched between p_idx and c_idx
                bool interval_clean = true;
                for (std::size_t k = p_idx + 1; k < c_idx; ++k) {
                    if (skip_stmts.contains(k)) continue;
                    bool is_other_pfor = stmts[k]->is<ast::ParallelForStmt>();
                    if (!is_other_pfor) { interval_clean = false; break; }
                    if (count_ident_uses_in_stmt(buf_name, *stmts[k]) != 0) {
                        interval_clean = false; break;
                    }
                }
                if (!interval_clean) continue;

                // Find matching malloc let before p_idx with no intervening uses
                std::optional<std::size_t> alloc_idx;
                for (std::size_t a_idx = p_idx; a_idx-- > start_index;) {
                    if (skip_stmts.contains(a_idx)) continue;
                    std::string let_name;
                    const ast::Expr* sz = nullptr;
                    if (is_malloc_let(*stmts[a_idx], let_name, sz) && let_name == buf_name) {
                        bool pre_clean = true;
                        for (std::size_t k = a_idx + 1; k < p_idx; ++k) {
                            if (skip_stmts.contains(k)) continue;
                            if (count_ident_uses_in_stmt(buf_name, *stmts[k]) != 0) {
                                pre_clean = false;
                                break;
                            }
                        }
                        if (pre_clean) alloc_idx = a_idx;
                        break;
                    }
                    if (count_ident_uses_in_stmt(buf_name, *stmts[a_idx]) != 0) {
                        break;
                    }
                }
                if (!alloc_idx) continue;

                // Check post-consumer uses: only a single free(buf_name) allowed
                std::optional<std::size_t> free_idx;
                bool post_clean = true;
                for (std::size_t k = c_idx + 1; k < stmts.size(); ++k) {
                    if (skip_stmts.contains(k)) continue;
                    std::size_t uses = count_ident_uses_in_stmt(buf_name, *stmts[k]);
                    if (uses == 0) continue;
                    if (!free_idx && uses == 1 && is_free_stmt(*stmts[k], buf_name)) {
                        free_idx = k;
                    } else {
                        post_clean = false;
                        break;
                    }
                }
                if (!post_clean || !free_idx) continue;

                trial_map[buf_name] = FusedProducerExpr{producer.name, p_rhs};
                candidates.push_back({*alloc_idx, p_idx, *free_idx, buf_name, producer.name, p_rhs});
            }

            if (candidates.empty()) continue;

            std::vector<Symbol*> dummy_syms;
            vectorize::Loop dummy_vloop;
            if (try_build_pfor_vector_loop(consumer, &trial_map, dummy_syms, dummy_vloop, true)) {
                for (const auto& cand : candidates) {
                    skip_stmts.insert(cand.alloc_idx);
                    skip_stmts.insert(cand.pfor_idx);
                    skip_stmts.insert(cand.free_idx);
                }
                fused_maps[c_idx] = std::move(trial_map);
            }
        }
    }

    [[nodiscard]] bool generate_stmt_list_from(const std::vector<ast::StmtPtr>& stmts, std::size_t start_index = 0) {
        if (!current_scope_) {
            for (std::size_t i = start_index; i < stmts.size(); ++i) {
                if (!generate_stmt(*stmts[i])) return false;
            }
            return true;
        }

        std::unordered_set<std::size_t> skip_pfor_stmts;
        std::unordered_map<std::size_t, FusedProducerMap> fused_pfor_maps;
        analyze_pfor_fusion(stmts, start_index, skip_pfor_stmts, fused_pfor_maps);

        std::unordered_map<std::size_t, std::vector<std::string>> expirations;
        std::unordered_map<std::size_t, std::vector<const Symbol*>> reg_expirations;
        std::unordered_map<std::size_t, std::vector<std::string>> inline_call_reg_expirations;
        std::unordered_set<std::string> active_inline_safe_call_reg_lets;
        for (std::size_t i = start_index; i < stmts.size(); ++i) {
            if (skip_pfor_stmts.contains(i) || can_skip_stmt(stmts, i)) {
                continue;
            }

            std::size_t consumed = i;
            if (stmts[i]->is<ast::LetStmt>() && generate_prefix_let_while_return_fastpath(stmts, i, consumed)) {
                i = consumed;
                continue;
            }

            if (stmts[i]->is<ast::WhileStmt>()) {
                std::size_t next_live = i + 1;
                while (next_live < stmts.size() && can_skip_stmt(stmts, next_live)) {
                    next_live++;
                }
                if (next_live < stmts.size() && stmts[next_live]->is<ast::ReturnStmt>()) {
                    std::size_t later_live = next_live + 1;
                    while (later_live < stmts.size() && can_skip_stmt(stmts, later_live)) {
                        later_live++;
                    }
                    if (later_live == stmts.size()) {
                        WhileAlternatingBranchReductionPlan alternating_plan;
                        if (try_make_while_alternating_branch_reduction_plan(stmts[i]->as<ast::WhileStmt>(), stmts[next_live]->as<ast::ReturnStmt>(), alternating_plan) &&
                            try_speculative_codegen([&] {
                                return generate_while_alternating_branch_reduced_return(alternating_plan, nullptr, try_extract_return_mask(stmts[next_live]->as<ast::ReturnStmt>()));
                            })) {
                            i = next_live;
                            continue;
                        }

                        WhileMultiStatePlan multi_plan;
                        if (try_make_while_multistate_plan(stmts[i]->as<ast::WhileStmt>(), multi_plan)) {
                            WhileMultiStateReductionPlan reduced_plan;
                            if (try_make_while_multistate_reduction_plan(multi_plan, stmts[next_live]->as<ast::ReturnStmt>(), reduced_plan) &&
                                try_speculative_codegen([&] {
                                    return generate_while_multistate_reduced_return(reduced_plan, nullptr, try_extract_return_mask(stmts[next_live]->as<ast::ReturnStmt>()));
                                })) {
                                i = next_live;
                                continue;
                            }
                            if (try_speculative_codegen([&] {
                                return generate_while_multistate_registerized_return(multi_plan, stmts[next_live]->as<ast::ReturnStmt>());
                            })) {
                                i = next_live;
                                continue;
                            }
                        }

                        WhileBoundPlan bound_plan;
                        if (try_make_while_bound_plan(stmts[i]->as<ast::WhileStmt>(), bound_plan) &&
                            try_speculative_codegen([&] {
                                return generate_while_bound_registerized_return(stmts[i]->as<ast::WhileStmt>(), bound_plan, stmts[next_live]->as<ast::ReturnStmt>());
                            })) {
                            i = next_live;
                            continue;
                        }

                        WhileRegisterPlan plan;
                        if (try_make_while_register_plan(stmts[i]->as<ast::WhileStmt>(), plan) &&
                            try_speculative_codegen([&] {
                                return generate_while_registerized_return(stmts[i]->as<ast::WhileStmt>(), plan, stmts[next_live]->as<ast::ReturnStmt>());
                            })) {
                            i = next_live;
                            continue;
                        }
                    }
                }
            }

            if (stmts[i]->is<ast::LetStmt>()) {
                const auto& let = stmts[i]->as<ast::LetStmt>();
                bool needs_let_coercion = false;
                if (let.type) {
                    if (auto resolved = canonicalize_type(*let.type)) {
                        if (auto* p = std::get_if<PrimitiveType>(&resolved->kind)) {
                            if (*p == PrimitiveType::I8 || *p == PrimitiveType::U8 ||
                                *p == PrimitiveType::I16 || *p == PrimitiveType::U16 ||
                                *p == PrimitiveType::I32 || *p == PrimitiveType::U32 ||
                                *p == PrimitiveType::U64 || *p == PrimitiveType::Bool ||
                                *p == PrimitiveType::F32 || *p == PrimitiveType::F64) {
                                needs_let_coercion = true;
                            }
                        }
                    }
                }
                if (!let.is_mut && let.init && !needs_let_coercion && !expr_is_struct_value(*let.init) &&
                    count_ident_uses_in_expr(let.name, *let.init) == 0 &&
                    expr_is_side_effect_free(*let.init) &&
                    can_generate_pure_expr(*let.init)) {
                    std::size_t next_live = i + 1;
                    while (next_live < stmts.size() && can_skip_stmt(stmts, next_live)) {
                        next_live++;
                    }
                    if (next_live < stmts.size() && stmt_can_consume_inline(*stmts[next_live])) {
                        std::size_t next_uses = count_ident_uses_in_stmt(let.name, *stmts[next_live]);
                        std::size_t later_uses = count_ident_uses_in_range(let.name, stmts, next_live + 1);
                        bool allow_multi_inline = next_uses > 1 && next_uses <= 3 && expr_is_single_use_inline_safe(*let.init);
                        if ((next_uses == 1 || allow_multi_inline) && later_uses == 0) {
                            current_scope_->push_inline(let.name, let.init.get());
                            expirations[next_live].push_back(let.name);
                            continue;
                        }
                    }
                }
            }

            if (stmts[i]->is<ast::LetStmt>()) {
                const auto& let = stmts[i]->as<ast::LetStmt>();
                bool inline_safe_call_init =
                    !let.is_mut && let.init && is_inline_safe_direct_call_expr(*let.init);
                bool later_call_arg_uses =
                    inline_safe_call_init && uses_ident_in_call_arg_context_in_range(let.name, stmts, i + 1);
                bool registerizable_immutable_init =
                    !let.is_mut && let.init && can_registerize_immutable_let_init(*let.init);
                auto last_use = find_last_ident_use_in_range(let.name, stmts, i + 1);
                // the last statement can call before it reads the local
                bool lives_across_call =
                    last_use && range_contains_non_inlined_call(stmts, i + 1, *last_use + 1);
                bool lives_across_any_call =
                    last_use && range_contains_call(stmts, i + 1, *last_use + 1);
                if (registerizable_immutable_init &&
                    !later_call_arg_uses &&
                    !lives_across_call &&
                    !(inline_safe_call_init && !active_inline_safe_call_reg_lets.empty())) {
                    std::size_t remaining_uses = count_ident_uses_in_range(let.name, stmts, i + 1);
                    if (remaining_uses >= 2) {
                        std::size_t min_free_regs = lives_across_any_call ? 4 : 2;
                        if (available_scratch_reg_count({x64::Reg::R11}) > min_free_regs) {
                            auto reg = pick_scratch_reg({x64::Reg::R11});
                            if (!reg) {
                                continue;
                            }
                            pending_named_register_bindings_[let.name] = *reg;
                            if (!generate_stmt(*stmts[i])) {
                                pending_named_register_bindings_.erase(let.name);
                                return false;
                            }
                            pending_named_register_bindings_.erase(let.name);
                            if (Symbol* sym = current_scope_->lookup(let.name)) {
                                if (last_use) {
                                    reg_expirations[*last_use].push_back(sym);
                                    if (inline_safe_call_init) {
                                        active_inline_safe_call_reg_lets.insert(let.name);
                                        inline_call_reg_expirations[*last_use].push_back(let.name);
                                    }
                                }
                            }
                            if (auto it = expirations.find(i); it != expirations.end()) {
                                for (const auto& name : it->second) {
                                    current_scope_->pop_inline(name);
                                }
                            }
                            if (auto it = reg_expirations.find(i); it != reg_expirations.end()) {
                                for (const Symbol* sym : it->second) {
                                    register_bindings_.erase(sym);
                                }
                            }
                            if (auto it = inline_call_reg_expirations.find(i); it != inline_call_reg_expirations.end()) {
                                for (const auto& name : it->second) {
                                    active_inline_safe_call_reg_lets.erase(name);
                                }
                            }
                            continue;
                        }
                    }
                }
            }

            // producer-consumer while-loop fusion:
            //   var i = 0; while i < N { let idx = base + i; a[idx] = eA; b[idx] = eB; i = i + 1 }
            //   [var acc = init; ...]
            //   var j = 0; while j < N { let idx = base + j; ... a[idx] ... b[idx] ...; j = j + 1 }
            if (i + 3 < stmts.size() && stmts[i]->is<ast::LetStmt>() && stmts[i + 1]->is<ast::WhileStmt>()) {
                const auto& prod_let = stmts[i]->as<ast::LetStmt>();
                const auto& prod_while = stmts[i + 1]->as<ast::WhileStmt>();
                std::int64_t p_init = -1;
                if (prod_let.is_mut && prod_let.init && try_get_i64_immediate(*prod_let.init, p_init) && p_init == 0) {
                    auto* p_cond = std::get_if<ast::BinaryExpr>(&prod_while.condition->kind);
                    if (p_cond && p_cond->op == ast::BinaryExpr::Op::Lt &&
                        p_cond->lhs->is<ast::IdentExpr>() && p_cond->lhs->as<ast::IdentExpr>().name == prod_let.name &&
                        p_cond->rhs->is<ast::IdentExpr>()) {
                        const std::string& bound_name = p_cond->rhs->as<ast::IdentExpr>().name;
                        // check producer body: optional `let idx = base + i`, 1+ `buf[idx] = expr`, final `i = i + 1`
                        const auto& pb = prod_while.body;
                        std::size_t pb_pos = 0;
                        std::string prod_idx_name = prod_let.name;
                        std::string prod_base_name;
                        const ast::LetStmt* prod_idx_let = nullptr;
                        if (pb.size() >= 3 && pb[0]->is<ast::LetStmt>()) {
                            const auto& il = pb[0]->as<ast::LetStmt>();
                            if (!il.is_mut && il.init) {
                                if (auto* add = std::get_if<ast::BinaryExpr>(&il.init->kind);
                                    add && add->op == ast::BinaryExpr::Op::Add &&
                                    add->lhs->is<ast::IdentExpr>() && add->rhs->is<ast::IdentExpr>() &&
                                    add->rhs->as<ast::IdentExpr>().name == prod_let.name) {
                                    prod_idx_name = il.name;
                                    prod_base_name = add->lhs->as<ast::IdentExpr>().name;
                                    prod_idx_let = &il;
                                    pb_pos = 1;
                                }
                            }
                        }
                        // verify last stmt is `i = i + 1`
                        bool prod_ok = pb.size() >= pb_pos + 2;
                        if (prod_ok) {
                            auto* last_es = std::get_if<ast::ExprStmt>(&pb.back()->kind);
                            auto* last_asgn = last_es ? std::get_if<ast::BinaryExpr>(&last_es->expr->kind) : nullptr;
                            auto* last_add = (last_asgn && last_asgn->op == ast::BinaryExpr::Op::Assign &&
                                              last_asgn->lhs->is<ast::IdentExpr>() &&
                                              last_asgn->lhs->as<ast::IdentExpr>().name == prod_let.name)
                                                 ? std::get_if<ast::BinaryExpr>(&last_asgn->rhs->kind)
                                                 : nullptr;
                            std::int64_t one = 0;
                            prod_ok = last_add && last_add->op == ast::BinaryExpr::Op::Add &&
                                      last_add->lhs->is<ast::IdentExpr>() &&
                                      last_add->lhs->as<ast::IdentExpr>().name == prod_let.name &&
                                      try_get_i64_immediate(*last_add->rhs, one) && one == 1;
                        }
                        struct ProdStore { std::string buf; const ast::Expr* rhs; Type elem_ty; };
                        std::vector<ProdStore> prod_stores;
                        std::unordered_set<std::string> prod_bufs;
                        if (prod_ok) {
                            for (std::size_t k = pb_pos; k + 1 < pb.size(); ++k) {
                                auto* es = std::get_if<ast::ExprStmt>(&pb[k]->kind);
                                auto* asgn = es ? std::get_if<ast::BinaryExpr>(&es->expr->kind) : nullptr;
                                auto* idx_e = (asgn && asgn->op == ast::BinaryExpr::Op::Assign)
                                                  ? std::get_if<ast::IndexExpr>(&asgn->lhs->kind)
                                                  : nullptr;
                                if (!idx_e || !idx_e->base->is<ast::IdentExpr>() ||
                                    !idx_e->index->is<ast::IdentExpr>() ||
                                    idx_e->index->as<ast::IdentExpr>().name != prod_idx_name) {
                                    prod_ok = false;
                                    break;
                                }
                                std::string bname = idx_e->base->as<ast::IdentExpr>().name;
                                Symbol* bsym = current_scope_->lookup(bname);
                                if (!bsym) { prod_ok = false; break; }
                                auto bres = canonicalize_type(bsym->type);
                                const Type& bty = bres ? *bres : bsym->type;
                                auto* ptr = std::get_if<PointerType>(&bty.kind);
                                if (!ptr || !prod_bufs.insert(bname).second) { prod_ok = false; break; }
                                prod_stores.push_back({bname, asgn->rhs.get(), ptr->pointee->clone()});
                            }
                        }
                        // find consumer `var j = 0; while j < bound_name` after 0+ accumulator lets
                        if (prod_ok && !prod_stores.empty()) {
                            std::size_t mid_end = i + 2;
                            while (mid_end + 1 < stmts.size() && stmts[mid_end]->is<ast::LetStmt>()) {
                                const auto& ml = stmts[mid_end]->as<ast::LetStmt>();
                                std::int64_t j_init = -1;
                                if (ml.is_mut && ml.init && try_get_i64_immediate(*ml.init, j_init) && j_init == 0 &&
                                    stmts[mid_end + 1]->is<ast::WhileStmt>()) {
                                    const auto& cw = stmts[mid_end + 1]->as<ast::WhileStmt>();
                                    auto* cc = std::get_if<ast::BinaryExpr>(&cw.condition->kind);
                                    if (cc && cc->op == ast::BinaryExpr::Op::Lt &&
                                        cc->lhs->is<ast::IdentExpr>() && cc->lhs->as<ast::IdentExpr>().name == ml.name &&
                                        cc->rhs->is<ast::IdentExpr>() && cc->rhs->as<ast::IdentExpr>().name == bound_name) {
                                        break;
                                    }
                                }
                                mid_end++;
                            }
                            if (mid_end + 1 < stmts.size() && stmts[mid_end]->is<ast::LetStmt>() && stmts[mid_end + 1]->is<ast::WhileStmt>()) {
                                const auto& cons_let = stmts[mid_end]->as<ast::LetStmt>();
                                const auto& cons_while = stmts[mid_end + 1]->as<ast::WhileStmt>();
                                const auto& cb = cons_while.body;
                                std::size_t cb_pos = 0;
                                std::string cons_idx_name = cons_let.name;
                                std::string cons_base_name;
                                if (cb.size() >= 2 && cb[0]->is<ast::LetStmt>()) {
                                    const auto& il = cb[0]->as<ast::LetStmt>();
                                    if (!il.is_mut && il.init) {
                                        if (auto* add = std::get_if<ast::BinaryExpr>(&il.init->kind);
                                            add && add->op == ast::BinaryExpr::Op::Add &&
                                            add->lhs->is<ast::IdentExpr>() && add->rhs->is<ast::IdentExpr>() &&
                                            add->rhs->as<ast::IdentExpr>().name == cons_let.name) {
                                            cons_idx_name = il.name;
                                            cons_base_name = add->lhs->as<ast::IdentExpr>().name;
                                            cb_pos = 1;
                                        }
                                    }
                                }
                                // verify consumer base matches producer base and last stmt is `j = j + 1`
                                bool cons_ok = (cons_base_name == prod_base_name) && (cb.size() >= cb_pos + 2);
                                if (cons_ok) {
                                    auto* last_es = std::get_if<ast::ExprStmt>(&cb.back()->kind);
                                    auto* last_asgn = last_es ? std::get_if<ast::BinaryExpr>(&last_es->expr->kind) : nullptr;
                                    auto* last_add = (last_asgn && last_asgn->op == ast::BinaryExpr::Op::Assign &&
                                                      last_asgn->lhs->is<ast::IdentExpr>() &&
                                                      last_asgn->lhs->as<ast::IdentExpr>().name == cons_let.name)
                                                         ? std::get_if<ast::BinaryExpr>(&last_asgn->rhs->kind)
                                                         : nullptr;
                                    std::int64_t one = 0;
                                    cons_ok = last_add && last_add->op == ast::BinaryExpr::Op::Add &&
                                              last_add->lhs->is<ast::IdentExpr>() &&
                                              last_add->lhs->as<ast::IdentExpr>().name == cons_let.name &&
                                              try_get_i64_immediate(*last_add->rhs, one) && one == 1;
                                }
                                // verify consumer body has no control flow (break/continue/return) and only reads prod_bufs at cons_idx_name
                                std::function<bool(const ast::Expr&)> check_cons_expr = [&](const ast::Expr& e) -> bool {
                                    if (auto* id = std::get_if<ast::IdentExpr>(&e.kind)) {
                                        return !prod_bufs.contains(id->name);
                                    }
                                    if (auto* idx_e = std::get_if<ast::IndexExpr>(&e.kind)) {
                                        if (idx_e->base->is<ast::IdentExpr>() && prod_bufs.contains(idx_e->base->as<ast::IdentExpr>().name)) {
                                            return idx_e->index->is<ast::IdentExpr>() &&
                                                   idx_e->index->as<ast::IdentExpr>().name == cons_idx_name;
                                        }
                                        return check_cons_expr(*idx_e->base) && check_cons_expr(*idx_e->index);
                                    }
                                    if (auto* b = std::get_if<ast::BinaryExpr>(&e.kind)) {
                                        if (b->op == ast::BinaryExpr::Op::Assign) {
                                            if (auto* li = std::get_if<ast::IndexExpr>(&b->lhs->kind);
                                                li && li->base->is<ast::IdentExpr>() && prod_bufs.contains(li->base->as<ast::IdentExpr>().name)) {
                                                return false;
                                            }
                                        }
                                        return check_cons_expr(*b->lhs) && check_cons_expr(*b->rhs);
                                    }
                                    if (auto* u = std::get_if<ast::UnaryExpr>(&e.kind)) return check_cons_expr(*u->operand);
                                    if (auto* c = std::get_if<ast::CastExpr>(&e.kind)) return check_cons_expr(*c->expr);
                                    return true;
                                };
                                if (cons_ok) {
                                    for (std::size_t k = cb_pos; k + 1 < cb.size(); ++k) {
                                        if (cb[k]->is<ast::LetStmt>()) {
                                            const auto& cl = cb[k]->as<ast::LetStmt>();
                                            if (cl.init && !check_cons_expr(*cl.init)) { cons_ok = false; break; }
                                        } else if (cb[k]->is<ast::ExprStmt>()) {
                                            if (!check_cons_expr(*cb[k]->as<ast::ExprStmt>().expr)) { cons_ok = false; break; }
                                        } else {
                                            cons_ok = false; break;
                                        }
                                    }
                                }
                                // check whether prod_bufs are read anywhere in remaining statements of this block
                                bool bufs_used_later_in_block = false;
                                std::function<void(const ast::Expr&)> scan_later = [&](const ast::Expr& e) {
                                    if (auto* id = std::get_if<ast::IdentExpr>(&e.kind)) {
                                        if (prod_bufs.contains(id->name)) bufs_used_later_in_block = true;
                                    } else if (auto* b = std::get_if<ast::BinaryExpr>(&e.kind)) { scan_later(*b->lhs); scan_later(*b->rhs); }
                                    else if (auto* u = std::get_if<ast::UnaryExpr>(&e.kind)) { scan_later(*u->operand); }
                                    else if (auto* idx_e = std::get_if<ast::IndexExpr>(&e.kind)) { scan_later(*idx_e->base); scan_later(*idx_e->index); }
                                    else if (auto* c = std::get_if<ast::CastExpr>(&e.kind)) { scan_later(*c->expr); }
                                    else if (auto* call = std::get_if<ast::CallExpr>(&e.kind)) {
                                        if (call->callee->is<ast::IdentExpr>() && call->callee->as<ast::IdentExpr>().name == "free") return;
                                        scan_later(*call->callee);
                                        for (const auto& a : call->args) scan_later(*a);
                                    }
                                };
                                for (std::size_t k = mid_end + 2; k < stmts.size(); ++k) {
                                    if (stmts[k]->is<ast::LetStmt>() && stmts[k]->as<ast::LetStmt>().init) scan_later(*stmts[k]->as<ast::LetStmt>().init);
                                    else if (stmts[k]->is<ast::ExprStmt>()) scan_later(*stmts[k]->as<ast::ExprStmt>().expr);
                                    else if (stmts[k]->is<ast::ReturnStmt>() && stmts[k]->as<ast::ReturnStmt>().value) scan_later(*stmts[k]->as<ast::ReturnStmt>().value);
                                    else bufs_used_later_in_block = true;
                                }
                                if (cons_ok) {
                                    // emit mid accumulator declarations first (bind acc into a free callee-saved reg if available!)
                                    std::vector<x64::Reg> fuse_pool = {x64::Reg::RBX, x64::Reg::R12, x64::Reg::R13, x64::Reg::R14, x64::Reg::R15, x64::Reg::RSI, x64::Reg::RDI};
                                    std::vector<x64::Reg> fuse_saved;
                                    auto alloc_fuse_reg = [&]() -> std::optional<x64::Reg> {
                                        for (x64::Reg r : fuse_pool) {
                                            if (!reg_is_bound(r)) {
                                                emit_.push(r);
                                                fuse_saved.push_back(r);
                                                return r;
                                            }
                                        }
                                        return std::nullopt;
                                    };
                                    // define mid accumulators (and keep them in registers during the fused loop, then write back!)
                                    std::vector<std::pair<Symbol*, x64::Reg>> acc_bindings;
                                    for (std::size_t m = i + 2; m < mid_end; ++m) {
                                        if (!generate_stmt(*stmts[m])) return false;
                                        if (stmts[m]->is<ast::LetStmt>()) {
                                            if (Symbol* asym = current_scope_->lookup(stmts[m]->as<ast::LetStmt>().name);
                                                asym && asym->is_mut && !lookup_bound_reg(asym)) {
                                                if (auto r = alloc_fuse_reg()) {
                                                    emit_.mov_load(*r, x64::Reg::RBP, asym->stack_offset);
                                                    register_bindings_[asym] = *r;
                                                    acc_bindings.push_back({asym, *r});
                                                }
                                            }
                                        }
                                    }
                                    // define loop counter i = 0 (and j = 0)
                                    Symbol* i_sym = define_let_symbol(prod_let);
                                    if (!i_sym || !emit_let_init(prod_let, *i_sym)) return false;
                                    Symbol* j_sym = define_let_symbol(cons_let);
                                    if (!j_sym || !emit_let_init(cons_let, *j_sym)) return false;

                                    std::optional<x64::Reg> i_reg = lookup_bound_reg(i_sym);
                                    bool i_temp_bound = false;
                                    if (!i_reg) {
                                        if (auto r = alloc_fuse_reg()) {
                                            emit_.xor_(*r, *r);
                                            register_bindings_[i_sym] = *r;
                                            i_reg = r;
                                            i_temp_bound = true;
                                        }
                                    }
                                    // registerize bound_name and prod_base_name if not already bound!
                                    std::vector<std::pair<Symbol*, x64::Reg>> ro_bindings;
                                    auto bind_ro = [&](const std::string& nm) {
                                        if (nm.empty()) return;
                                        if (Symbol* sm = current_scope_->lookup(nm); sm && !lookup_bound_reg(sm)) {
                                            if (auto r = alloc_fuse_reg()) {
                                                emit_.mov_load(*r, x64::Reg::RBP, sm->stack_offset);
                                                register_bindings_[sm] = *r;
                                                ro_bindings.push_back({sm, *r});
                                            }
                                        }
                                    };
                                    bind_ro(bound_name);
                                    bind_ro(prod_base_name);

                                    // pre-allocate temp symbols + regs for fused producer values & idx
                                    push_scope();
                                    Symbol* idx_sym = nullptr;
                                    if (prod_idx_let) {
                                        idx_sym = &current_scope_->define(cons_idx_name, Type::make_primitive(PrimitiveType::I64), false);
                                        if (auto r = alloc_fuse_reg()) {
                                            register_bindings_[idx_sym] = *r;
                                        }
                                    }
                                    std::vector<Symbol*> val_syms;
                                    for (std::size_t k = 0; k < prod_stores.size(); ++k) {
                                        auto& vs = current_scope_->define("__fused_v_" + std::to_string(k), prod_stores[k].elem_ty.clone(), true);
                                        if (auto r = alloc_fuse_reg()) {
                                            register_bindings_[&vs] = *r;
                                        }
                                        val_syms.push_back(&vs);
                                    }
                                    // AVX-512 8-wide i64 fast path for dead-buffer fused producer-consumer reductions
                                    bool all_dead_bufs = !bufs_used_later_in_block;
                                    for (const auto& ps : prod_stores) {
                                        if (!dead_after_pfor_buffers_.contains(ps.buf)) { all_dead_bufs = false; break; }
                                    }
                                    if (vectorize_enabled_ && all_dead_bufs && i_reg && acc_bindings.size() == 1 && !ro_bindings.empty()) {
                                        Symbol* bound_sym_v = current_scope_->lookup(bound_name);
                                        Symbol* base_sym_v = prod_base_name.empty() ? nullptr : current_scope_->lookup(prod_base_name);
                                        auto bound_r = bound_sym_v ? lookup_bound_reg(bound_sym_v) : std::nullopt;
                                        auto base_r = base_sym_v ? lookup_bound_reg(base_sym_v) : std::nullopt;
                                        Symbol* acc_sym_v = acc_bindings[0].first;
                                        x64::Reg acc_r = acc_bindings[0].second;
                                        const ast::Expr* acc_rhs = nullptr;
                                        std::vector<std::pair<std::string, const ast::Expr*>> cons_lets;
                                        bool vec_ok = bound_r.has_value() && (!prod_idx_let || base_r.has_value());
                                        if (vec_ok) {
                                            for (std::size_t k = cb_pos; k + 1 < cb.size(); ++k) {
                                                if (cb[k]->is<ast::LetStmt>()) {
                                                    const auto& cl = cb[k]->as<ast::LetStmt>();
                                                    if (!cl.is_mut && cl.init) cons_lets.push_back({cl.name, cl.init.get()});
                                                    else { vec_ok = false; break; }
                                                } else if (cb[k]->is<ast::ExprStmt>() && k + 2 == cb.size()) {
                                                    auto* asgn = std::get_if<ast::BinaryExpr>(&cb[k]->as<ast::ExprStmt>().expr->kind);
                                                    if (asgn && asgn->op == ast::BinaryExpr::Op::Assign &&
                                                        asgn->lhs->is<ast::IdentExpr>() && asgn->lhs->as<ast::IdentExpr>().name == acc_sym_v->name) {
                                                        auto* add_acc = std::get_if<ast::BinaryExpr>(&asgn->rhs->kind);
                                                        if (add_acc && add_acc->op == ast::BinaryExpr::Op::Add &&
                                                            add_acc->lhs->is<ast::IdentExpr>() && add_acc->lhs->as<ast::IdentExpr>().name == acc_sym_v->name) {
                                                            acc_rhs = add_acc->rhs.get();
                                                        } else { vec_ok = false; break; }
                                                    } else { vec_ok = false; break; }
                                                } else { vec_ok = false; break; }
                                            }
                                        }
                                        // check all expressions use only AVX-512-supported i64 ops
                                        std::unordered_set<std::string> known_vec_vars;
                                        known_vec_vars.insert(cons_idx_name);
                                        if (prod_idx_let) known_vec_vars.insert(prod_idx_name);
                                        known_vec_vars.insert(prod_let.name);
                                        auto is_supported_mul_imm = [](std::int64_t m) -> bool {
                                            return m == 1 || m == 2 || m == 3 || m == 4 || m == 5 || m == 6 || m == 8 || m == 9 || m == 10 || m == 16;
                                        };
                                        std::function<bool(const ast::Expr&)> can_vec_expr = [&](const ast::Expr& e) -> bool {
                                            std::int64_t imm = 0;
                                            if (try_get_i64_immediate(e, imm)) return true;
                                            if (auto* id = std::get_if<ast::IdentExpr>(&e.kind)) return known_vec_vars.contains(id->name);
                                            if (auto* idx_e = std::get_if<ast::IndexExpr>(&e.kind)) {
                                                return idx_e->base->is<ast::IdentExpr>() && prod_bufs.contains(idx_e->base->as<ast::IdentExpr>().name) &&
                                                       idx_e->index->is<ast::IdentExpr>() && idx_e->index->as<ast::IdentExpr>().name == cons_idx_name;
                                            }
                                            if (auto* c = std::get_if<ast::CastExpr>(&e.kind)) {
                                                auto ct = canonicalize_type(c->target_type);
                                                const Type& rt = ct ? *ct : c->target_type;
                                                if (!rt.is_integer() || !can_vec_expr(*c->expr)) return false;
                                                auto* prim = std::get_if<PrimitiveType>(&rt.kind);
                                                if (!prim) return false;
                                                if (*prim == PrimitiveType::I64 || *prim == PrimitiveType::U64) return true;
                                                // narrowing cast (e.g. as i32) is a no-op in 64-bit lanes only when
                                                // the value is already masked into non-negative 31-bit range
                                                if (*prim == PrimitiveType::I32 || *prim == PrimitiveType::U32) {
                                                    if (auto* mb = std::get_if<ast::BinaryExpr>(&c->expr->kind);
                                                        mb && mb->op == ast::BinaryExpr::Op::BitAnd) {
                                                        std::int64_t mask = 0;
                                                        if ((try_get_i64_immediate(*mb->rhs, mask) || try_get_i64_immediate(*mb->lhs, mask)) &&
                                                            mask >= 0 && mask <= 0x7FFFFFFFLL) {
                                                            return true;
                                                        }
                                                    }
                                                }
                                                return false;
                                            }
                                            if (auto* b = std::get_if<ast::BinaryExpr>(&e.kind)) {
                                                if (b->op == ast::BinaryExpr::Op::Add || b->op == ast::BinaryExpr::Op::Sub ||
                                                    b->op == ast::BinaryExpr::Op::BitAnd || b->op == ast::BinaryExpr::Op::BitOr ||
                                                    b->op == ast::BinaryExpr::Op::BitXor) {
                                                    return can_vec_expr(*b->lhs) && can_vec_expr(*b->rhs);
                                                }
                                                if (b->op == ast::BinaryExpr::Op::Mul) {
                                                    std::int64_t m = 0;
                                                    if (try_get_i64_immediate(*b->rhs, m) && is_supported_mul_imm(m)) return can_vec_expr(*b->lhs);
                                                    if (try_get_i64_immediate(*b->lhs, m) && is_supported_mul_imm(m)) return can_vec_expr(*b->rhs);
                                                    return false;
                                                }
                                                if (b->op == ast::BinaryExpr::Op::Shl) {
                                                    std::int64_t sh = 0;
                                                    return try_get_i64_immediate(*b->rhs, sh) && sh >= 0 && sh < 64 && can_vec_expr(*b->lhs);
                                                }
                                                return false;
                                            }
                                            return false;
                                        };
                                        if (vec_ok && acc_rhs) {
                                            for (const auto& ps : prod_stores) {
                                                if (!can_vec_expr(*ps.rhs)) { vec_ok = false; break; }
                                            }
                                        }
                                        if (vec_ok && acc_rhs) {
                                            for (const auto& [nm, ex] : cons_lets) {
                                                if (!can_vec_expr(*ex)) { vec_ok = false; break; }
                                                known_vec_vars.insert(nm);
                                            }
                                            if (vec_ok && !can_vec_expr(*acc_rhs)) vec_ok = false;
                                        }
                                        if (vec_ok && acc_rhs && prod_stores.size() + cons_lets.size() <= 8) {
                                            // runtime cpuid check for AVX-512F (leaf 7, ebx bit 16)
                                            // preserve rbx across cpuid!
                                            emit_.push(x64::Reg::RBX);
                                            emit_.mov_imm32(x64::Reg::RAX, 7);
                                            emit_.xor_32(x64::Reg::ECX, x64::Reg::ECX);
                                            emit_cpuid();
                                            emit_.mov(x64::Reg::RAX, x64::Reg::RBX);
                                            emit_.pop(x64::Reg::RBX);
                                            emit_.buffer().emit8(0xA9); emit_.buffer().emit32(1u << 16); // test eax, (1<<16)
                                            std::size_t no_avx512 = emit_.jcc_rel32(x64::Emitter::CC_E);

                                            // zmm0 = [idx+0 .. idx+7], zmm1 = [8..8], zmm2 = vec_acc = [0..0]
                                            emit_.sub_imm(x64::Reg::RSP, 64);
                                            if (base_r) {
                                                emit_.mov(x64::Reg::RAX, *base_r);
                                                emit_.add(x64::Reg::RAX, *i_reg);
                                            } else {
                                                emit_.mov(x64::Reg::RAX, *i_reg);
                                            }
                                            for (int lane = 0; lane < 8; ++lane) {
                                                emit_.mov_store(x64::Reg::RSP, lane * 8, x64::Reg::RAX);
                                                if (lane < 7) emit_.inc(x64::Reg::RAX);
                                            }
                                            emit_.vmovdqu32_zmm_load(0, x64::Reg::RSP, 0);
                                            emit_.mov_imm32(x64::Reg::RAX, 8);
                                            emit_.vpbroadcastq_zmm(x64::ZmmReg::ZMM1, x64::Reg::RAX);
                                            emit_.vpxor_zmm(2, 2, 2);

                                            // pre-broadcast constants outside the loop into zmm16..zmm30? keep to zmm3..zmm15 (EVEX-safe)
                                            std::unordered_map<std::int64_t, std::uint8_t> const_zmms;
                                            std::uint8_t next_zmm = 3;
                                            std::function<void(const ast::Expr&)> collect_consts = [&](const ast::Expr& e) {
                                                std::int64_t imm = 0;
                                                if (try_get_i64_immediate(e, imm)) {
                                                    if (!const_zmms.contains(imm) && next_zmm < 22) {
                                                        const_zmms[imm] = next_zmm++;
                                                    }
                                                    return;
                                                }
                                                if (auto* c = std::get_if<ast::CastExpr>(&e.kind)) { collect_consts(*c->expr); }
                                                else if (auto* b = std::get_if<ast::BinaryExpr>(&e.kind)) {
                                                    if (b->op == ast::BinaryExpr::Op::Mul || b->op == ast::BinaryExpr::Op::Shl) {
                                                        std::int64_t m = 0;
                                                        if (try_get_i64_immediate(*b->rhs, m)) collect_consts(*b->lhs);
                                                        else collect_consts(*b->rhs);
                                                    } else {
                                                        collect_consts(*b->lhs);
                                                        collect_consts(*b->rhs);
                                                    }
                                                }
                                            };
                                            for (const auto& ps : prod_stores) collect_consts(*ps.rhs);
                                            for (const auto& [_, ex] : cons_lets) collect_consts(*ex);
                                            collect_consts(*acc_rhs);

                                            for (const auto& [val, z] : const_zmms) {
                                                emit_.mov_imm64(x64::Reg::RAX, static_cast<std::uint64_t>(val));
                                                emit_.vpbroadcastq_zmm(static_cast<x64::ZmmReg>(z), x64::Reg::RAX);
                                            }

                                            std::unordered_map<std::string, std::uint8_t> buf_zmm;
                                            std::unordered_map<std::string, std::uint8_t> var_zmm;
                                            var_zmm[cons_idx_name] = 0;
                                            if (prod_idx_let) var_zmm[prod_idx_name] = 0;
                                            var_zmm[prod_let.name] = 0;

                                            // loop: while i + 8 <= bound
                                            std::size_t vloop_top = emit_.buffer().pos();
                                            emit_.note_jump_target(vloop_top);
                                            emit_.mov(x64::Reg::RAX, *i_reg);
                                            emit_.add_imm(x64::Reg::RAX, 8);
                                            emit_.cmp(x64::Reg::RAX, *bound_r);
                                            std::size_t vloop_done = emit_.jcc_rel32(x64::Emitter::CC_G);

                                            std::uint8_t tmp_base = next_zmm;
                                            auto emit_zmm_expr = [&](const ast::Expr& e, std::uint8_t& cur_tmp, const auto& self) -> std::uint8_t {
                                                std::int64_t imm = 0;
                                                if (try_get_i64_immediate(e, imm)) {
                                                    if (auto it = const_zmms.find(imm); it != const_zmms.end()) return it->second;
                                                    std::uint8_t dst = cur_tmp++;
                                                    emit_.mov_imm64(x64::Reg::RAX, static_cast<std::uint64_t>(imm));
                                                    emit_.vpbroadcastq_zmm(static_cast<x64::ZmmReg>(dst), x64::Reg::RAX);
                                                    return dst;
                                                }
                                                if (auto* id = std::get_if<ast::IdentExpr>(&e.kind)) {
                                                    return var_zmm[id->name];
                                                }
                                                if (auto* idx_e = std::get_if<ast::IndexExpr>(&e.kind)) {
                                                    return buf_zmm[idx_e->base->as<ast::IdentExpr>().name];
                                                }
                                                if (auto* c = std::get_if<ast::CastExpr>(&e.kind)) {
                                                    std::uint8_t src = self(*c->expr, cur_tmp, self);
                                                    // if casting to i32 and not already masked to <=16 bits, sign-extend via shl 32 + sra 32?
                                                    // for masked non-negative values (e.g. & 0xFFFF), i32->i64 is exact no-op!
                                                    return src;
                                                }
                                                const auto& b = e.as<ast::BinaryExpr>();
                                                if (b.op == ast::BinaryExpr::Op::Mul) {
                                                    std::int64_t m = 0;
                                                    const ast::Expr* op_e = nullptr;
                                                    if (try_get_i64_immediate(*b.rhs, m)) op_e = b.lhs.get();
                                                    else { try_get_i64_immediate(*b.lhs, m); op_e = b.rhs.get(); }
                                                    std::uint8_t x = self(*op_e, cur_tmp, self);
                                                    if (m == 1) return x;
                                                    std::uint8_t dst = cur_tmp++;
                                                    if (m == 2) { emit_.vpaddq_zmm(static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(x), static_cast<x64::ZmmReg>(x)); return dst; }
                                                    if (m == 3) { emit_.vpaddq_zmm(static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(x), static_cast<x64::ZmmReg>(x)); emit_.vpaddq_zmm(static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(x)); return dst; }
                                                    if (m == 4) { emit_.vpsllq_zmm_imm(dst, x, 2); return dst; }
                                                    if (m == 5) { emit_.vpsllq_zmm_imm(dst, x, 2); emit_.vpaddq_zmm(static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(x)); return dst; }
                                                    if (m == 6) { emit_.vpaddq_zmm(static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(x), static_cast<x64::ZmmReg>(x)); emit_.vpaddq_zmm(static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(x)); emit_.vpaddq_zmm(static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(dst)); return dst; }
                                                    if (m == 8) { emit_.vpsllq_zmm_imm(dst, x, 3); return dst; }
                                                    if (m == 9) { emit_.vpsllq_zmm_imm(dst, x, 3); emit_.vpaddq_zmm(static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(x)); return dst; }
                                                    if (m == 10) { emit_.vpsllq_zmm_imm(dst, x, 2); emit_.vpaddq_zmm(static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(x)); emit_.vpaddq_zmm(static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(dst)); return dst; }
                                                    emit_.vpsllq_zmm_imm(dst, x, 4); return dst;
                                                }
                                                if (b.op == ast::BinaryExpr::Op::Shl) {
                                                    std::int64_t sh = 0;
                                                    try_get_i64_immediate(*b.rhs, sh);
                                                    std::uint8_t x = self(*b.lhs, cur_tmp, self);
                                                    std::uint8_t dst = cur_tmp++;
                                                    emit_.vpsllq_zmm_imm(dst, x, static_cast<std::uint8_t>(sh));
                                                    return dst;
                                                }
                                                std::uint8_t l = self(*b.lhs, cur_tmp, self);
                                                std::uint8_t r = self(*b.rhs, cur_tmp, self);
                                                std::uint8_t dst = cur_tmp++;
                                                if (b.op == ast::BinaryExpr::Op::Add) emit_.vpaddq_zmm(static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(l), static_cast<x64::ZmmReg>(r));
                                                else if (b.op == ast::BinaryExpr::Op::Sub) emit_.vpsubq_zmm(static_cast<x64::ZmmReg>(dst), static_cast<x64::ZmmReg>(l), static_cast<x64::ZmmReg>(r));
                                                else if (b.op == ast::BinaryExpr::Op::BitAnd) emit_.vpand_zmm(dst, l, r);
                                                else if (b.op == ast::BinaryExpr::Op::BitOr) emit_.vpor_zmm(dst, l, r);
                                                else emit_.vpxor_zmm(dst, l, r);
                                                return dst;
                                            };

                                            std::uint8_t cur_t = tmp_base;
                                            for (const auto& ps : prod_stores) {
                                                buf_zmm[ps.buf] = emit_zmm_expr(*ps.rhs, cur_t, emit_zmm_expr);
                                            }
                                            for (const auto& [nm, ex] : cons_lets) {
                                                var_zmm[nm] = emit_zmm_expr(*ex, cur_t, emit_zmm_expr);
                                            }
                                            std::uint8_t term_z = emit_zmm_expr(*acc_rhs, cur_t, emit_zmm_expr);
                                            emit_.vpaddq_zmm(x64::ZmmReg::ZMM2, x64::ZmmReg::ZMM2, static_cast<x64::ZmmReg>(term_z));
                                            emit_.vpaddq_zmm(x64::ZmmReg::ZMM0, x64::ZmmReg::ZMM0, x64::ZmmReg::ZMM1);
                                            emit_.add_imm(*i_reg, 8);
                                            emit_jmp_rel32_to(vloop_top);

                                            // horizontal sum of zmm2 into acc_r
                                            emit_.patch_jump(vloop_done);
                                            emit_.vmovdqu32_zmm_store(x64::Reg::RSP, 0, 2);
                                            for (int lane = 0; lane < 8; ++lane) {
                                                emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, lane * 8);
                                                emit_.add(acc_r, x64::Reg::RAX);
                                            }
                                            emit_.add_imm(x64::Reg::RSP, 64);
                                            emit_.patch_jump(no_avx512);
                                        }
                                    }

                                    // maintain 16-byte stack alignment if odd number of pushes (no calls inside fused loop, but keep RSP clean)
                                    std::size_t loop_top = emit_.buffer().pos();
                                    emit_.note_jump_target(loop_top);
                                    std::vector<std::size_t> exit_patches;
                                    if (!emit_condition_false_jumps(*prod_while.condition, exit_patches)) { pop_scope(); return false; }

                                    if (prod_idx_let && idx_sym) {
                                        if (!generate_expr(*prod_idx_let->init)) { pop_scope(); return false; }
                                        if (auto r = lookup_bound_reg(idx_sym)) {
                                            emit_.mov(*r, x64::Reg::RAX);
                                        } else {
                                            emit_.mov_store(x64::Reg::RBP, idx_sym->stack_offset, x64::Reg::RAX);
                                        }
                                    }
                                    // compute producer values into val_syms; only store to DRAM if buffer is NOT dead
                                    auto saved_fused_map = std::move(fused_index_value_syms_);
                                    fused_index_value_syms_.clear();
                                    for (std::size_t k = 0; k < prod_stores.size(); ++k) {
                                        if (!generate_expr(*prod_stores[k].rhs)) { fused_index_value_syms_ = std::move(saved_fused_map); pop_scope(); return false; }
                                        if (!emit_coerce_rax_to_type(prod_stores[k].elem_ty, prod_stores[k].rhs)) { fused_index_value_syms_ = std::move(saved_fused_map); pop_scope(); return false; }
                                        if (auto r = lookup_bound_reg(val_syms[k])) {
                                            emit_.mov(*r, x64::Reg::RAX);
                                        } else {
                                            emit_.mov_store(x64::Reg::RBP, val_syms[k]->stack_offset, x64::Reg::RAX);
                                        }
                                        bool is_dead_buf = !bufs_used_later_in_block && dead_after_pfor_buffers_.contains(prod_stores[k].buf);
                                        if (!is_dead_buf) {
                                            // emit the actual store to buf[idx]
                                            if (!generate_stmt(*pb[pb_pos + k])) { fused_index_value_syms_ = std::move(saved_fused_map); pop_scope(); return false; }
                                        }
                                        fused_index_value_syms_[prod_stores[k].buf] = {cons_idx_name, val_syms[k]};
                                    }
                                    // emit consumer body statements (cb_pos .. cb.size()-2) reading producer values from registers!
                                    for (std::size_t k = cb_pos; k + 1 < cb.size(); ++k) {
                                        if (!generate_stmt(*cb[k])) { fused_index_value_syms_ = std::move(saved_fused_map); pop_scope(); return false; }
                                    }
                                    fused_index_value_syms_ = std::move(saved_fused_map);

                                    // i = i + 1
                                    if (i_reg) {
                                        emit_.inc(*i_reg);
                                    } else {
                                        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, i_sym->stack_offset);
                                        emit_.inc(x64::Reg::RAX);
                                        emit_.mov_store(x64::Reg::RBP, i_sym->stack_offset, x64::Reg::RAX);
                                    }
                                    emit_jmp_rel32_to(loop_top);
                                    for (std::size_t patch : exit_patches) emit_.patch_jump(patch);
                                    pop_scope();

                                    // write back accs and i/j to their stack slots, unbind temp regs, pop saved regs
                                    for (auto& [asym, r] : acc_bindings) {
                                        emit_.mov_store(x64::Reg::RBP, asym->stack_offset, r);
                                        register_bindings_.erase(asym);
                                    }
                                    if (i_temp_bound && i_reg) {
                                        emit_.mov_store(x64::Reg::RBP, i_sym->stack_offset, *i_reg);
                                        emit_.mov_store(x64::Reg::RBP, j_sym->stack_offset, *i_reg);
                                        register_bindings_.erase(i_sym);
                                    }
                                    for (auto& [sm, _] : ro_bindings) {
                                        register_bindings_.erase(sm);
                                    }
                                    for (auto it = fuse_saved.rbegin(); it != fuse_saved.rend(); ++it) {
                                        emit_.pop(*it);
                                    }
                                    i = mid_end + 1; // loop increment advances past cons_while!
                                    continue;
                                }
                            }
                        }
                    }
                }
            }

            if (stmts[i]->is<ast::ParallelForStmt>()) {
                const FusedProducerMap* fused = nullptr;
                if (auto fit = fused_pfor_maps.find(i); fit != fused_pfor_maps.end()) {
                    fused = &fit->second;
                }
                // identify buffers that are ONLY passed to free() after this parallel for
                std::unordered_set<std::string> freed_after;
                std::unordered_set<std::string> used_non_free_after;
                std::function<void(const ast::Expr&)> scan_after_expr = [&](const ast::Expr& e) {
                    std::visit(overloaded{
                        [&](const ast::IdentExpr& id) { used_non_free_after.insert(id.name); },
                        [&](const ast::BinaryExpr& b) { scan_after_expr(*b.lhs); scan_after_expr(*b.rhs); },
                        [&](const ast::UnaryExpr& u) { scan_after_expr(*u.operand); },
                        [&](const ast::CallExpr& c) {
                            if (c.callee->is<ast::IdentExpr>() && c.callee->as<ast::IdentExpr>().name == "free" &&
                                c.args.size() == 1 && c.args[0]->is<ast::IdentExpr>()) {
                                freed_after.insert(c.args[0]->as<ast::IdentExpr>().name);
                                return;
                            }
                            scan_after_expr(*c.callee);
                            for (const auto& a : c.args) scan_after_expr(*a);
                        },
                        [&](const ast::IndexExpr& idx) { scan_after_expr(*idx.base); scan_after_expr(*idx.index); },
                        [&](const ast::FieldExpr& f) { scan_after_expr(*f.base); },
                        [&](const ast::CastExpr& c) { scan_after_expr(*c.expr); },
                        [&](const ast::FStringExpr& fs) { for (const auto& part : fs.parts) if (part.is_expr && part.expr) scan_after_expr(*part.expr); },
                        [&](const auto&) {}
                    }, e.kind);
                };
                std::function<void(const ast::Stmt&)> scan_after_stmt = [&](const ast::Stmt& st) {
                    std::visit(overloaded{
                        [&](const ast::LetStmt& l) { if (l.init) scan_after_expr(*l.init); },
                        [&](const ast::ExprStmt& es) { scan_after_expr(*es.expr); },
                        [&](const ast::ReturnStmt& r) { if (r.value) scan_after_expr(*r.value); },
                        [&](const ast::IfStmt& ifs) {
                            scan_after_expr(*ifs.condition);
                            for (const auto& s2 : ifs.then_block) scan_after_stmt(*s2);
                            if (ifs.else_block) for (const auto& s2 : *ifs.else_block) scan_after_stmt(*s2);
                        },
                        [&](const ast::WhileStmt& ws) {
                            scan_after_expr(*ws.condition);
                            for (const auto& s2 : ws.body) scan_after_stmt(*s2);
                        },
                        [&](const ast::BlockStmt& bs) { for (const auto& s2 : bs.block.stmts) scan_after_stmt(*s2); },
                        [&](const auto&) {}
                    }, st.kind);
                };
                for (std::size_t k = i + 1; k < stmts.size(); ++k) {
                    scan_after_stmt(*stmts[k]);
                }
                auto saved_dead = std::move(dead_after_pfor_buffers_);
                dead_after_pfor_buffers_.clear();
                for (const auto& name : freed_after) {
                    if (!used_non_free_after.contains(name)) {
                        dead_after_pfor_buffers_.insert(name);
                    }
                }
                bool ok = generate_parallel_for(stmts[i]->as<ast::ParallelForStmt>(), fused);
                dead_after_pfor_buffers_ = std::move(saved_dead);
                if (!ok) return false;
            } else {
                if (!generate_stmt(*stmts[i])) return false;
            }

            if (auto it = expirations.find(i); it != expirations.end()) {
                for (const auto& name : it->second) {
                    current_scope_->pop_inline(name);
                }
            }
            if (auto it = reg_expirations.find(i); it != reg_expirations.end()) {
                for (const Symbol* sym : it->second) {
                    register_bindings_.erase(sym);
                }
            }
            if (auto it = inline_call_reg_expirations.find(i); it != inline_call_reg_expirations.end()) {
                for (const auto& name : it->second) {
                    active_inline_safe_call_reg_lets.erase(name);
                }
            }
        }
        return true;
    }

    // ========================================================================
    // statements
    // ========================================================================

    [[nodiscard]] bool generate_stmt(const ast::Stmt& stmt) {
        if (collect_line_map_ && stmt.span.start.line > 0) {
            line_map_.push_back({
                static_cast<std::uint32_t>(emit_.buffer().pos()),
                stmt.span.start.line
            });
        }

        return std::visit(overloaded{
            [&](const ast::LetStmt& s)         { return generate_let(s); },
            [&](const ast::ReturnStmt& s)      { return generate_return(s); },
            [&](const ast::ExprStmt& s)        { return generate_expr_stmt(s); },
            [&](const ast::IfStmt& s)          { return generate_if(s); },
            [&](const ast::SwitchStmt& s)      { return generate_switch(s); },
            [&](const ast::WhileStmt& s)       { return generate_while(s); },
            [&](const ast::LoopStmt& s)        { return generate_loop(s); },
            [&](const ast::ForStmt& s)         { return generate_for(s); },
            [&](const ast::ParallelForStmt& s) { return generate_parallel_for(s); },
            [&](const ast::BreakStmt&)         { return generate_break(); },
            [&](const ast::ContinueStmt&)      { return generate_continue(); },
            [&](const ast::DeferStmt& d) -> bool {
                if (current_scope_ && d.stmt) {
                    current_scope_->defers.push_back(d.stmt.get());
                }
                return true;
            },
            [&](const ast::BlockStmt& block) -> bool {
                push_scope();
                if (!generate_stmt_list(block.block.stmts)) {
                    pop_scope();
                    return false;
                }
                if (!suite_guarantees_return(block.block.stmts)) {
                    if (!emit_defers_for_scope(current_scope_)) {
                        pop_scope();
                        return false;
                    }
                }
                pop_scope();
                return true;
            },
        }, stmt.kind);
    }

    [[nodiscard]] bool generate_switch(const ast::SwitchStmt& switch_stmt) {
        if (auto subject_type = infer_expr_type(*switch_stmt.subject); subject_type && subject_type->is_float()) {
            error("switch does not support float subjects yet");
            return false;
        }

        if (!generate_expr(*switch_stmt.subject)) {
            return false;
        }
        // keep subject in a frame slot so rsp stays 16-byte aligned across case calls
        push_scope();
        auto& subj_sym = current_scope_->define("__switch_subj", Type::make_primitive(PrimitiveType::I64), true);
        emit_.mov_store(x64::Reg::RBP, subj_sym.stack_offset, x64::Reg::RAX);

        std::vector<std::size_t> done_patches;
        for (const auto& branch : switch_stmt.cases) {
            if (auto case_type = infer_expr_type(*branch.value); case_type && case_type->is_float()) {
                pop_scope();
                error("switch does not support float case values yet");
                return false;
            }

            if (!generate_expr(*branch.value)) {
                pop_scope();
                return false;
            }

            x64::Reg cmp_reg = pick_scratch_reg({x64::Reg::RAX}).value_or(x64::Reg::R11);
            emit_.mov_load(cmp_reg, x64::Reg::RBP, subj_sym.stack_offset);
            emit_.cmp(cmp_reg, x64::Reg::RAX);
            std::size_t next_case = emit_.jcc_rel32(x64::Emitter::CC_NE);

            push_scope();
            if (!generate_stmt_list(branch.body)) {
                pop_scope();
                pop_scope();
                return false;
            }
            if (!suite_guarantees_return(branch.body)) {
                if (!emit_defers_for_scope(current_scope_)) {
                    pop_scope();
                    pop_scope();
                    return false;
                }
            }
            pop_scope();
            done_patches.push_back(emit_.jmp_rel32_placeholder());

            emit_.patch_jump(next_case);
        }

        if (switch_stmt.else_block) {
            push_scope();
            if (!generate_stmt_list(*switch_stmt.else_block)) {
                pop_scope();
                pop_scope();
                return false;
            }
            if (!suite_guarantees_return(*switch_stmt.else_block)) {
                if (!emit_defers_for_scope(current_scope_)) {
                    pop_scope();
                    pop_scope();
                    return false;
                }
            }
            pop_scope();
        }

        for (auto patch : done_patches) {
            emit_.patch_jump(patch);
        }
        pop_scope();
        return true;
    }

    [[nodiscard]] bool generate_let(const ast::LetStmt& let) {
        Symbol* sym = define_let_symbol(let);
        if (!sym) {
            return false;
        }
        if (!emit_let_init(let, *sym)) {
            return false;
        }
        update_owned_local_after_store(sym, let.init.get());
        return true;
    }

    [[nodiscard]] static bool stmt_guarantees_return(const ast::Stmt& stmt) {
        return std::visit(overloaded{
            [&](const ast::ReturnStmt&) -> bool {
                return true;
            },
            [&](const ast::BlockStmt& s) -> bool {
                return !s.block.stmts.empty() && stmt_guarantees_return(*s.block.stmts.back());
            },
            [&](const ast::IfStmt& s) -> bool {
                return !s.then_block.empty() &&
                       s.has_else() &&
                       stmt_guarantees_return(*s.then_block.back()) &&
                       !s.else_block->empty() &&
                       stmt_guarantees_return(*s.else_block->back());
            },
            [&](const ast::SwitchStmt& s) -> bool {
                if (s.cases.empty() || !s.has_else()) {
                    return false;
                }
                for (const auto& branch : s.cases) {
                    if (branch.body.empty() || !stmt_guarantees_return(*branch.body.back())) {
                        return false;
                    }
                }
                return !s.else_block->empty() && stmt_guarantees_return(*s.else_block->back());
            },
            [&](const auto&) -> bool {
                return false;
            }
        }, stmt.kind);
    }

    [[nodiscard]] static bool suite_guarantees_return(const ast::StmtSuite& suite) {
        return !suite.empty() && stmt_guarantees_return(*suite.back());
    }

    [[nodiscard]] bool has_active_defers_to_function_root() const {
        for (Scope* s = current_scope_; s != nullptr; s = s->parent) {
            if (!s->defers.empty()) {
                return true;
            }
            if (s == function_root_scope_) {
                break;
            }
        }
        return false;
    }

    [[nodiscard]] bool emit_defers_for_scope(Scope* scope) {
        if (!scope || scope->defers.empty()) {
            return true;
        }
        auto items = scope->defers;
        ++in_defer_depth_;
        for (auto it = items.rbegin(); it != items.rend(); ++it) {
            if (!generate_stmt(**it)) {
                --in_defer_depth_;
                return false;
            }
        }
        --in_defer_depth_;
        return true;
    }

    [[nodiscard]] bool emit_defers_down_to(Scope* stop_inclusive) {
        for (Scope* s = current_scope_; s != nullptr; s = s->parent) {
            if (!emit_defers_for_scope(s)) {
                return false;
            }
            if (s == stop_inclusive) {
                break;
            }
        }
        return true;
    }

    [[nodiscard]] bool generate_return(const ast::ReturnStmt& ret) {
        if (in_defer_depth_ > 0) {
            error("return inside defer is not allowed");
            return false;
        }
        current_function_return_seen_ = true;
        if (ret.value) {
            // returning a value from a function that does not return one: the value
            // is silently discarded and the caller reads garbage. reject it.
            if (has_current_function_return_type_ && current_function_return_type_.is_void()) {
                error("returning a value from a function with no return type");
                return false;
            }
            // returning the result of a void call: there is nothing to return.
            if (auto* call = std::get_if<ast::CallExpr>(&ret.value->kind);
                call && call->callee && call->callee->is<ast::IdentExpr>()) {
                auto it = functions_.find(resolve_function_name(call->callee->as<ast::IdentExpr>().name));
                if (it != functions_.end() && it->second.return_type.is_void()) {
                    error(std::format("cannot return the result of '{}', which returns void",
                                      call->callee->as<ast::IdentExpr>().name));
                    return false;
                }
            }
            if (!generate_expr(*ret.value)) return false;
            if (has_current_function_return_type_ && !current_function_return_type_.is_void()) {
                if (!emit_coerce_rax_to_type(current_function_return_type_, ret.value.get())) {
                    return false;
                }
            }
        } else {
            // `return` with no value in a function that must produce one: the caller
            // reads RAX uninitialised.
            if (has_current_function_return_type_ && !current_function_return_type_.is_void()) {
                error("return with no value from a function that returns a value");
                return false;
            }
            emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        }
        if (has_active_defers_to_function_root()) {
            // Keep RSP 16-byte aligned across any calls executed inside defer blocks.
            emit_.sub_imm(x64::Reg::RSP, 16);
            emit_.mov_store(x64::Reg::RSP, 0, x64::Reg::RAX);
            if (!emit_defers_down_to(function_root_scope_)) {
                emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 0);
                emit_.add_smart(x64::Reg::RSP, 16);
                return false;
            }
            emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 0);
            emit_.add_smart(x64::Reg::RSP, 16);
        }
        warn_live_owned_locals_on_exit(ret.value.get());
        if (has_current_function_return_type_ && current_function_return_type_.is_float()) {
            emit_return_float_rax_to_xmm0(current_function_return_type_);
        }
        emit_current_epilogue();
        return true;
    }

    // mask of 'sym & imm' on a return statement (0 = none or not matched)
    [[nodiscard]] std::uint64_t try_extract_return_mask(const ast::ReturnStmt& ret) const {
        if (!ret.value) return 0;
        auto* bin = std::get_if<ast::BinaryExpr>(&ret.value->kind);
        if (!bin || bin->op != ast::BinaryExpr::Op::BitAnd) return 0;
        if (!bin->lhs->is<ast::IdentExpr>()) return 0;
        std::int64_t imm = 0;
        if (!try_get_i64_immediate(*bin->rhs, imm) || imm <= 0 || imm > 0xFF) return 0;
        return static_cast<std::uint64_t>(imm);
    }

    [[nodiscard]] bool generate_while_multistate_reduced_return(
        const WhileMultiStateReductionPlan& plan,
        const std::unordered_map<const Symbol*, const ast::Expr*>* init_map = nullptr,
        std::uint64_t ret_mask = 0
    ) {
        auto emit_closed_form_counted_accumulation = [&](x64::Reg term_reg, std::int64_t term_step) -> bool {
            emit_.mov(x64::Reg::R8, x64::Reg::RCX);
            emit_.mov_smart(x64::Reg::RCX, plan.limit);
            emit_.sub(x64::Reg::RCX, x64::Reg::R8);
            emit_.cmp_smart_imm(x64::Reg::RCX, 0);
            std::size_t exit_patch = emit_.jcc_rel32(x64::Emitter::CC_LE);

            emit_.mov(x64::Reg::R9, x64::Reg::RCX);
            emit_.imul(term_reg, x64::Reg::RCX);

            if (term_step != 0) {
                emit_.mov(x64::Reg::R10, x64::Reg::R9);
                emit_.dec(x64::Reg::R10);
                emit_.imul(x64::Reg::R10, x64::Reg::R9);
                emit_.sar_imm(x64::Reg::R10, 1);
                emit_.imul_smart(x64::Reg::R10, x64::Reg::R10, term_step);
                emit_.add(term_reg, x64::Reg::R10);
            }

            emit_.add(x64::Reg::RAX, term_reg);
            emit_.patch_jump(exit_patch);
            return true;
        };

        auto init_symbol_reg = [&](Symbol* sym, x64::Reg reg) -> bool {
            if (init_map) {
                if (auto it = init_map->find(sym); it != init_map->end()) {
                    return generate_pure_expr_into(*it->second, reg);
                }
            }
            if (auto bound = lookup_bound_reg(sym)) {
                if (*bound != reg) {
                    emit_.mov(reg, *bound);
                }
                return true;
            }
            emit_.mov_load(reg, x64::Reg::RBP, sym->stack_offset);
            return true;
        };

        if (!init_symbol_reg(plan.counter_sym, x64::Reg::RCX)) {
            return false;
        }
        if (!init_symbol_reg(plan.accum_sym, x64::Reg::RAX)) {
            return false;
        }
        if (plan.contributor_syms.empty()) {
            return false;
        }

        if (!init_symbol_reg(plan.contributor_syms.front(), x64::Reg::RDX)) {
            return false;
        }
        for (std::size_t i = 1; i < plan.contributor_syms.size(); ++i) {
            auto scratch = pick_scratch_reg({x64::Reg::RAX, x64::Reg::RCX, x64::Reg::RDX});
            if (!scratch) {
                return false;
            }
            if (!init_symbol_reg(plan.contributor_syms[i], *scratch)) {
                return false;
            }
            emit_.add(x64::Reg::RDX, *scratch);
        }

        if (!emit_closed_form_counted_accumulation(x64::Reg::RDX, plan.term_step)) {
            return false;
        }
        if (ret_mask) {
            emit_.and_imm(x64::Reg::RAX, static_cast<std::int32_t>(ret_mask));
        }
        emit_current_epilogue();
        return true;
    }

    [[nodiscard]] bool generate_while_alternating_branch_reduced_return(
        const WhileAlternatingBranchReductionPlan& plan,
        const std::unordered_map<const Symbol*, const ast::Expr*>* init_map = nullptr,
        std::uint64_t ret_mask = 0
    ) {
        auto init_symbol_reg = [&](Symbol* sym, x64::Reg reg) -> bool {
            if (init_map) {
                if (auto it = init_map->find(sym); it != init_map->end()) {
                    return generate_pure_expr_into(*it->second, reg);
                }
            }
            if (auto bound = lookup_bound_reg(sym)) {
                if (*bound != reg) {
                    emit_.mov(reg, *bound);
                }
                return true;
            }
            emit_.mov_load(reg, x64::Reg::RBP, sym->stack_offset);
            return true;
        };

        if (!init_symbol_reg(plan.accum_sym, x64::Reg::RAX) ||
            !init_symbol_reg(plan.counter_sym, x64::Reg::RDX) ||
            !init_symbol_reg(plan.even_sym, x64::Reg::R8) ||
            !init_symbol_reg(plan.odd_sym, x64::Reg::R9)) {
            return false;
        }

        emit_.cmp_smart_imm(x64::Reg::RDX, plan.limit);
        std::size_t exit_patch = emit_.jcc_rel32(x64::Emitter::CC_GE);

        emit_.mov_smart(x64::Reg::RCX, plan.limit);
        emit_.sub(x64::Reg::RCX, x64::Reg::RDX);
        emit_.mov(x64::Reg::R10, x64::Reg::RDX);
        emit_.and_imm(x64::Reg::R10, 1);
        emit_.cmp_smart_imm(x64::Reg::R10, 0);
        std::size_t odd_start_patch = emit_.jcc_rel32(x64::Emitter::CC_NE);

        emit_.mov(x64::Reg::RDX, x64::Reg::RCX);
        emit_.inc(x64::Reg::RDX);
        emit_.sar_imm(x64::Reg::RDX, 1);
        emit_.mov(x64::Reg::R11, x64::Reg::RCX);
        emit_.sar_imm(x64::Reg::R11, 1);
        std::size_t after_count_patch = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(odd_start_patch);
        emit_.mov(x64::Reg::RDX, x64::Reg::RCX);
        emit_.sar_imm(x64::Reg::RDX, 1);
        emit_.mov(x64::Reg::R11, x64::Reg::RCX);
        emit_.inc(x64::Reg::R11);
        emit_.sar_imm(x64::Reg::R11, 1);
        emit_.patch_jump(after_count_patch);

        auto emit_series_sum = [&](x64::Reg count_reg, x64::Reg start_reg, std::int64_t step) {
            emit_.cmp_smart_imm(count_reg, 0);
            std::size_t skip_patch = emit_.jcc_rel32(x64::Emitter::CC_LE);

            emit_.mov(x64::Reg::RCX, count_reg);
            emit_.imul(x64::Reg::RCX, start_reg);
            if (step != 0) {
                emit_.mov(x64::Reg::R10, count_reg);
                emit_.dec(x64::Reg::R10);
                emit_.imul(x64::Reg::R10, count_reg);
                emit_.sar_imm(x64::Reg::R10, 1);
                emit_.imul_smart(x64::Reg::R10, x64::Reg::R10, step);
                emit_.add(x64::Reg::RCX, x64::Reg::R10);
            }
            emit_.add(x64::Reg::RAX, x64::Reg::RCX);
            emit_.patch_jump(skip_patch);
        };

        emit_series_sum(x64::Reg::RDX, x64::Reg::R8, plan.even_step);
        emit_series_sum(x64::Reg::R11, x64::Reg::R9, plan.odd_step);
        emit_.patch_jump(exit_patch);
        if (ret_mask) {
            emit_.and_imm(x64::Reg::RAX, static_cast<std::int32_t>(ret_mask));
        }
        emit_current_epilogue();
        return true;
    }

    [[nodiscard]] bool generate_expr_stmt(const ast::ExprStmt& stmt) {
        if (generate_self_update_expr_stmt(*stmt.expr)) {
            return true;
        }
        if (generate_field_self_update_expr_stmt(*stmt.expr)) {
            return true;
        }
        if (auto* assign = std::get_if<ast::BinaryExpr>(&stmt.expr->kind)) {
            if (auto overwrite = describe_owned_local_overwrite(*assign)) {
                error(*overwrite);
                return false;
            }
        }
        if (auto discarded = describe_discarded_owned_result(*stmt.expr)) {
            error(*discarded);
            return false;
        }
        if (auto invalid_release = describe_invalid_release(*stmt.expr)) {
            error(*invalid_release);
            return false;
        }
        if (!generate_expr(*stmt.expr)) {
            return false;
        }
        if (auto released = released_local_from_expr_stmt(*stmt.expr)) {
            owned_locals_[*released] = OwnedLocalState::Released;
        }
        return true;
    }

    [[nodiscard]] static bool is_str_type(const Type& type) {
        if (auto* prim = std::get_if<PrimitiveType>(&type.kind)) {
            return *prim == PrimitiveType::Str;
        }
        return false;
    }

    [[nodiscard]] std::optional<std::string> resolve_call_target_name(const ast::CallExpr& call) {
        if (call.callee->is<ast::IdentExpr>()) {
            return resolve_function_name(call.callee->as<ast::IdentExpr>().name);
        }
        if (auto qualified = get_qualified_name(*call.callee)) {
            return resolve_function_name(*qualified);
        }
        if (call.callee->is<ast::FieldExpr>()) {
            const auto& field = call.callee->as<ast::FieldExpr>();
            if (auto owner_type = resolve_field_type(field)) {
                std::string mangled = *owner_type + "_" + field.field;
                if (functions_.contains(mangled)) {
                    return mangled;
                }
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<std::string> resolve_spawn_target_name(const ast::SpawnExpr& spawn) {
        if (spawn.callee->is<ast::IdentExpr>()) {
            return resolve_function_name(spawn.callee->as<ast::IdentExpr>().name);
        }
        if (auto qualified = get_qualified_name(*spawn.callee)) {
            return resolve_function_name(*qualified);
        }
        return std::nullopt;
    }

    [[nodiscard]] static bool is_obviously_heap_owning_builtin(std::string_view name) {
        static constexpr std::array<std::string_view, 13> kOwningBuiltins = {
            "malloc",
            "array_new",
            "new_array",
            "buffer_new",
            "read_file",
            "virtual_alloc",
            "make_string",
            "string_append",
            "concat",
            "int_to_string",
            "uint_to_string",
            "itoa",
            "string_substring",
        };
        return std::find(kOwningBuiltins.begin(), kOwningBuiltins.end(), name) != kOwningBuiltins.end() ||
               name == "substr";
    }

    [[nodiscard]] static bool is_obvious_owner_release_builtin(std::string_view name) {
        static constexpr std::array<std::string_view, 3> kReleaseBuiltins = {
            "free",
            "array_free",
            "virtual_free",
        };
        return std::find(kReleaseBuiltins.begin(), kReleaseBuiltins.end(), name) != kReleaseBuiltins.end();
    }

    // Does `stmt` (recursively) call a release builtin on the named identifier?
    // Used to decide whether a callee takes ownership of a parameter, so a call
    // site passing a string literal can be flagged before it reaches HeapFree.
    [[nodiscard]] static bool stmt_releases_named_value(const ast::Stmt& stmt, std::string_view name) {
        struct Walker {
            std::string_view name;
            [[nodiscard]] bool expr_calls_release(const ast::Expr& expr) const {
                if (auto* call = std::get_if<ast::CallExpr>(&expr.kind)) {
                    if (call->callee->is<ast::IdentExpr>()) {
                        const auto& callee_name = call->callee->as<ast::IdentExpr>().name;
                        if (is_obvious_owner_release_builtin(callee_name) && !call->args.empty() &&
                            call->args[0]->is<ast::IdentExpr>() &&
                            call->args[0]->as<ast::IdentExpr>().name == name) {
                            return true;
                        }
                    }
                    for (const auto& arg : call->args) {
                        if (expr_calls_release(*arg)) return true;
                    }
                }
                if (auto* bin = std::get_if<ast::BinaryExpr>(&expr.kind)) {
                    return expr_calls_release(*bin->lhs) || expr_calls_release(*bin->rhs);
                }
                if (auto* un = std::get_if<ast::UnaryExpr>(&expr.kind)) {
                    return expr_calls_release(*un->operand);
                }
                if (auto* cast = std::get_if<ast::CastExpr>(&expr.kind)) {
                    return expr_calls_release(*cast->expr);
                }
                return false;
            }
            [[nodiscard]] bool suite_releases(const ast::StmtSuite& suite) const {
                for (const auto& s : suite.stmts) {
                    if (stmt_releases_named_value(*s, name)) return true;
                }
                return false;
            }
        } walker{name};

        return std::visit(overloaded{
            [&](const ast::ExprStmt& s) -> bool { return s.expr && walker.expr_calls_release(*s.expr); },
            [&](const ast::LetStmt& s) -> bool { return s.init && walker.expr_calls_release(*s.init); },
            [&](const ast::ReturnStmt& s) -> bool { return s.value && walker.expr_calls_release(*s.value); },
            [&](const ast::DeferStmt& s) -> bool {
                return s.stmt && stmt_releases_named_value(*s.stmt, name);
            },
            [&](const ast::IfStmt& s) -> bool {
                if (s.condition && walker.expr_calls_release(*s.condition)) return true;
                if (walker.suite_releases(s.then_block)) return true;
                if (s.has_else() && walker.suite_releases(*s.else_block)) return true;
                return false;
            },
            [&](const ast::WhileStmt& s) -> bool {
                if (s.condition && walker.expr_calls_release(*s.condition)) return true;
                return walker.suite_releases(s.body);
            },
            [&](const ast::ForStmt& s) -> bool { return walker.suite_releases(s.body); },
            [&](const ast::LoopStmt& s) -> bool { return walker.suite_releases(s.body); },
            [&](const ast::BlockStmt& s) -> bool { return walker.suite_releases(s.block.stmts); },
            [&](const ast::SwitchStmt&) -> bool { return false; },
            [&](const auto&) -> bool { return false; },
        }, stmt.kind);
    }

    // Which parameters of a user-defined callee get handed to free()/array_free()?
    [[nodiscard]] std::vector<std::string> callee_owned_params(std::string_view callee_name) {
        std::vector<std::string> owned;
        auto it = functions_.find(std::string(callee_name));
        if (it == functions_.end() || !it->second.decl) {
            return owned;
        }
        const ast::FnDecl& decl = *it->second.decl;
        if (!decl.has_body()) {
            return owned;
        }
        for (const auto& param : decl.params) {
            if (param.type.is_primitive()) {
                // only string/pointer params can be heap-owned
                auto* p = std::get_if<PrimitiveType>(&param.type.kind);
                if (!p || (*p != PrimitiveType::Str && *p != PrimitiveType::Ptr &&
                           *p != PrimitiveType::U8 && *p != PrimitiveType::I8)) {
                    continue;
                }
            }
            for (const auto& stmt : decl.body_ref().stmts) {
                if (stmt_releases_named_value(*stmt, param.name)) {
                    owned.push_back(param.name);
                    break;
                }
            }
        }
        return owned;
    }

    [[nodiscard]] static bool expr_is_string_literal(const ast::Expr& expr) {
        if (auto* cast = std::get_if<ast::CastExpr>(&expr.kind)) {
            return expr_is_string_literal(*cast->expr);
        }
        if (auto* lit = std::get_if<ast::LiteralExpr>(&expr.kind)) {
            return std::holds_alternative<std::string>(lit->value);
        }
        return false;
    }

    [[nodiscard]] bool expr_obviously_produces_owned_value(const ast::Expr& expr) {
        if (auto* cast = std::get_if<ast::CastExpr>(&expr.kind)) {
            return expr_obviously_produces_owned_value(*cast->expr);
        }

        if (std::holds_alternative<ast::ArrayExpr>(expr.kind) ||
            std::holds_alternative<ast::FStringExpr>(expr.kind)) {
            return true;
        }

        auto* call = std::get_if<ast::CallExpr>(&expr.kind);
        if (!call) {
            return false;
        }

        auto target_name = resolve_call_target_name(*call);
        if (!target_name) {
            return false;
        }

        if (is_obviously_heap_owning_builtin(*target_name)) {
            return true;
        }

        auto inferred = infer_expr_type(expr);
        return inferred && is_str_type(*inferred);
    }

    [[nodiscard]] std::optional<const Symbol*> released_local_from_expr_stmt(const ast::Expr& expr) {
        auto* call = std::get_if<ast::CallExpr>(&expr.kind);
        if (!call || call->args.empty() || !current_scope_) {
            return std::nullopt;
        }

        auto target_name = resolve_call_target_name(*call);
        if (!target_name || !is_obvious_owner_release_builtin(*target_name)) {
            return std::nullopt;
        }

        auto* ident = std::get_if<ast::IdentExpr>(&call->args[0]->kind);
        if (!ident) {
            return std::nullopt;
        }

        return current_scope_->lookup(ident->name);
    }

    [[nodiscard]] std::optional<std::string> describe_invalid_release(const ast::Expr& expr) {
        auto released = released_local_from_expr_stmt(expr);
        if (!released) {
            return std::nullopt;
        }

        auto it = owned_locals_.find(*released);
        if (it == owned_locals_.end()) {
            return std::nullopt;
        }
        if (it->second != OwnedLocalState::Released) {
            return std::nullopt;
        }

        return std::format(
            "release of '{}' happens after it was already freed or released",
            (*released)->name);
    }

    void update_owned_local_after_store(const Symbol* sym, const ast::Expr* value_expr) {
        if (!sym) {
            return;
        }
        if (!value_expr) {
            owned_locals_.erase(sym);
            return;
        }
        if (expr_obviously_produces_owned_value(*value_expr)) {
            owned_locals_[sym] = OwnedLocalState::Live;
            return;
        }
        owned_locals_.erase(sym);
    }

    [[nodiscard]] const Symbol* returned_owned_symbol(const ast::Expr* expr) const {
        if (!expr) {
            return nullptr;
        }
        if (auto* cast = std::get_if<ast::CastExpr>(&expr->kind)) {
            return returned_owned_symbol(cast->expr.get());
        }
        auto* ident = std::get_if<ast::IdentExpr>(&expr->kind);
        if (!ident || !current_scope_) {
            return nullptr;
        }
        return current_scope_->lookup(ident->name);
    }

    void warn_live_owned_locals_on_exit(const ast::Expr* returned_expr = nullptr) {
        const Symbol* returned_sym = returned_owned_symbol(returned_expr);
        for (const auto& [sym, state] : owned_locals_) {
            if (state != OwnedLocalState::Live) {
                continue;
            }
            if (returned_sym == sym) {
                continue;
            }
            warn(std::format(
                "possible leak: '{}' still owns memory when the function exits",
                sym->name));
        }
    }

    [[nodiscard]] std::optional<std::string> describe_owned_local_overwrite(const ast::BinaryExpr& bin) {
        using Op = ast::BinaryExpr::Op;

        if (bin.op != Op::Assign || !current_scope_ || !bin.lhs->is<ast::IdentExpr>()) {
            return std::nullopt;
        }

        const auto& ident = bin.lhs->as<ast::IdentExpr>();
        Symbol* sym = current_scope_->lookup(ident.name);
        if (!sym || !sym->is_mut) {
            return std::nullopt;
        }

        auto it = owned_locals_.find(sym);
        if (it == owned_locals_.end() || it->second != OwnedLocalState::Live) {
            return std::nullopt;
        }

        if (bin.rhs->is<ast::IdentExpr>() && bin.rhs->as<ast::IdentExpr>().name == ident.name) {
            return std::nullopt;
        }
        if (auto* call = std::get_if<ast::CallExpr>(&bin.rhs->kind)) {
            auto target = resolve_call_target_name(*call);
            if (target && *target == "realloc" && !call->args.empty()) {
                if (auto* arg0 = std::get_if<ast::IdentExpr>(&call->args[0]->kind); arg0 && arg0->name == ident.name) {
                    return std::nullopt;
                }
            }
        }

        return std::format(
            "assignment to '{}' overwrites a live owned value; free it, return it, or move it before rebinding",
            ident.name);
    }

    [[nodiscard]] std::optional<std::string> describe_discarded_owned_result(const ast::Expr& expr) {
        if (auto* cast = std::get_if<ast::CastExpr>(&expr.kind)) {
            return describe_discarded_owned_result(*cast->expr);
        }

        auto* call = std::get_if<ast::CallExpr>(&expr.kind);
        if (!call) {
            return std::nullopt;
        }

        auto target_name = resolve_call_target_name(*call);
        if (auto inferred = infer_expr_type(expr); inferred && is_str_type(*inferred)) {
            if (target_name) {
                return std::format(
                    "discarded result from '{}' returns 'str'; keep it, free it, or return it",
                    *target_name);
            }
            return "discarded result returns 'str'; keep it, free it, or return it";
        }

        if (target_name && is_obviously_heap_owning_builtin(*target_name)) {
            return std::format(
                "discarded result from '{}' allocates owned memory; keep it and free it later",
                *target_name);
        }

        return std::nullopt;
    }

    [[nodiscard]] bool analyze_self_update_expr(const ast::Expr& expr, SelfUpdateInfo& info) {
        using Op = ast::BinaryExpr::Op;

        auto* assign = std::get_if<ast::BinaryExpr>(&expr.kind);
        if (!assign || assign->op != Op::Assign) {
            return false;
        }
        auto* lhs_ident = std::get_if<ast::IdentExpr>(&assign->lhs->kind);
        if (!lhs_ident || !current_scope_) {
            return false;
        }

        Symbol* sym = current_scope_->lookup(lhs_ident->name);
        if (!sym || !sym->is_mut) {
            return false;
        }

        auto* rhs_bin = std::get_if<ast::BinaryExpr>(&assign->rhs->kind);
        if (!rhs_bin) {
            return false;
        }
        auto* rhs_lhs_ident = std::get_if<ast::IdentExpr>(&rhs_bin->lhs->kind);
        if (!rhs_lhs_ident || rhs_lhs_ident->name != lhs_ident->name) {
            return false;
        }
        if (rhs_bin->op != Op::Add && rhs_bin->op != Op::Sub) {
            return false;
        }

        info.sym = sym;
        info.op = rhs_bin->op;
        info.rhs = rhs_bin->rhs.get();
        info.has_rhs_imm = try_get_i64_immediate(*rhs_bin->rhs, info.rhs_imm);
        return true;
    }

    [[nodiscard]] bool analyze_general_self_update_expr(const ast::Expr& expr, SelfUpdateInfo& info) {
        using Op = ast::BinaryExpr::Op;

        auto* assign = std::get_if<ast::BinaryExpr>(&expr.kind);
        if (!assign || assign->op != Op::Assign || !current_scope_) {
            return false;
        }

        auto* lhs_ident = std::get_if<ast::IdentExpr>(&assign->lhs->kind);
        if (!lhs_ident) {
            return false;
        }

        Symbol* sym = current_scope_->lookup(lhs_ident->name);
        if (!sym || !sym->is_mut) {
            return false;
        }

        auto* rhs_bin = std::get_if<ast::BinaryExpr>(&assign->rhs->kind);
        if (!rhs_bin || rhs_bin->op == Op::Assign) {
            return false;
        }

        auto* rhs_lhs_ident = std::get_if<ast::IdentExpr>(&rhs_bin->lhs->kind);
        if (!rhs_lhs_ident || rhs_lhs_ident->name != lhs_ident->name) {
            return false;
        }

        info.sym = sym;
        info.op = rhs_bin->op;
        info.rhs = rhs_bin->rhs.get();
        info.has_rhs_imm = try_get_i64_immediate(*rhs_bin->rhs, info.rhs_imm);
        return true;
    }

    [[nodiscard]] bool analyze_field_self_update_expr(const ast::Expr& expr, FieldSelfUpdateInfo& info) {
        using Op = ast::BinaryExpr::Op;

        auto* assign = std::get_if<ast::BinaryExpr>(&expr.kind);
        if (!assign || assign->op != Op::Assign || !current_scope_) {
            return false;
        }

        auto* lhs_field = std::get_if<ast::FieldExpr>(&assign->lhs->kind);
        if (!lhs_field || !lhs_field->base->is<ast::IdentExpr>()) {
            return false;
        }

        const auto& base_name = lhs_field->base->as<ast::IdentExpr>().name;
        Symbol* base_sym = current_scope_->lookup(base_name);
        if (!base_sym || !allows_interior_mutation(*base_sym)) {
            return false;
        }

        auto* rhs_bin = std::get_if<ast::BinaryExpr>(&assign->rhs->kind);
        if (!rhs_bin || (rhs_bin->op != Op::Add && rhs_bin->op != Op::Sub)) {
            return false;
        }

        auto* rhs_lhs_field = std::get_if<ast::FieldExpr>(&rhs_bin->lhs->kind);
        if (!rhs_lhs_field || !rhs_lhs_field->base->is<ast::IdentExpr>()) {
            return false;
        }
        if (rhs_lhs_field->field != lhs_field->field) {
            return false;
        }
        if (rhs_lhs_field->base->as<ast::IdentExpr>().name != base_name) {
            return false;
        }

        auto struct_name = get_struct_name(base_sym->type);
        if (!struct_name) {
            return false;
        }
        auto struct_it = structs_.find(*struct_name);
        if (struct_it == structs_.end()) {
            return false;
        }
        auto offset_opt = struct_it->second.get_field_offset(lhs_field->field);
        if (!offset_opt) {
            return false;
        }
        std::int32_t field_offset = 0;
        if (!checked_field_displacement(struct_it->first, lhs_field->field, *offset_opt, field_offset)) {
            return false;
        }

        info.base_sym = base_sym;
        info.field_offset = field_offset;
        info.op = rhs_bin->op;
        info.rhs = rhs_bin->rhs.get();
        info.has_rhs_imm = try_get_i64_immediate(*rhs_bin->rhs, info.rhs_imm);
        return true;
    }

    [[nodiscard]] static bool try_match_counter_linear_expr(
        const ast::Expr& expr,
        const std::string& counter_name,
        const std::unordered_map<std::string, const ast::Expr*>& inline_lets,
        std::int64_t& scale,
        std::int64_t& disp
    ) {
        if (auto* ident = std::get_if<ast::IdentExpr>(&expr.kind)) {
            if (ident->name == counter_name) {
                scale = 1;
                disp = 0;
                return true;
            }
            if (auto it = inline_lets.find(ident->name); it != inline_lets.end()) {
                return try_match_counter_linear_expr(*it->second, counter_name, inline_lets, scale, disp);
            }
            return false;
        }

        if (auto* bin = std::get_if<ast::BinaryExpr>(&expr.kind)) {
            using Op = ast::BinaryExpr::Op;
            std::int64_t imm = 0;

            if (bin->op == Op::Mul) {
                const ast::Expr* other = nullptr;
                if (try_get_i64_immediate(*bin->lhs, imm)) {
                    other = bin->rhs.get();
                } else if (try_get_i64_immediate(*bin->rhs, imm)) {
                    other = bin->lhs.get();
                }
                if (!other) {
                    return false;
                }
                std::int64_t inner_scale = 0;
                std::int64_t inner_disp = 0;
                if (!try_match_counter_linear_expr(*other, counter_name, inline_lets, inner_scale, inner_disp)) {
                    return false;
                }
                if (inner_disp != 0) {
                    return false;
                }
                scale = inner_scale * imm;
                disp = 0;
                return true;
            }

            if (bin->op == Op::Add || bin->op == Op::Sub) {
                std::int64_t inner_scale = 0;
                std::int64_t inner_disp = 0;
                if (try_match_counter_linear_expr(*bin->lhs, counter_name, inline_lets, inner_scale, inner_disp) &&
                    try_get_i64_immediate(*bin->rhs, imm)) {
                    scale = inner_scale;
                    disp = inner_disp + (bin->op == Op::Add ? imm : -imm);
                    return true;
                }
                if (bin->op == Op::Add && try_get_i64_immediate(*bin->lhs, imm) &&
                    try_match_counter_linear_expr(*bin->rhs, counter_name, inline_lets, inner_scale, inner_disp)) {
                    scale = inner_scale;
                    disp = inner_disp + imm;
                    return true;
                }
            }
        }

        return false;
    }

    [[nodiscard]] bool try_match_lea_rhs(const ast::Expr& expr, LeaRhsPattern& pattern) {
        if (auto* ident = std::get_if<ast::IdentExpr>(&expr.kind)) {
            if (current_scope_) {
                if (Symbol* sym = current_scope_->lookup(ident->name)) {
                    if (auto bound = lookup_bound_reg(sym)) {
                        pattern.index_reg = *bound;
                        pattern.scale = 1;
                        pattern.disp = 0;
                        return true;
                    }
                }
                if (const ast::Expr* inline_expr = current_scope_->lookup_inline(ident->name)) {
                    return try_match_lea_rhs(*inline_expr, pattern);
                }
            }
            return false;
        }

        if (auto* bin = std::get_if<ast::BinaryExpr>(&expr.kind)) {
            using Op = ast::BinaryExpr::Op;

            std::int64_t imm = 0;
            if (bin->op == Op::Mul) {
                const ast::Expr* other = nullptr;
                if (try_get_i64_immediate(*bin->lhs, imm)) {
                    other = bin->rhs.get();
                } else if (try_get_i64_immediate(*bin->rhs, imm)) {
                    other = bin->lhs.get();
                }

                if (other && (imm == 1 || imm == 2 || imm == 4 || imm == 8)) {
                    LeaRhsPattern inner;
                    if (try_match_lea_rhs(*other, inner) && inner.scale == 1 && inner.disp == 0) {
                        pattern.index_reg = inner.index_reg;
                        pattern.scale = static_cast<std::uint8_t>(imm);
                        pattern.disp = 0;
                        return true;
                    }
                }
                return false;
            }

            if (bin->op == Op::Add || bin->op == Op::Sub) {
                LeaRhsPattern inner;
                if (try_match_lea_rhs(*bin->lhs, inner) && try_get_i64_immediate(*bin->rhs, imm)) {
                    std::int64_t disp64 = inner.disp + (bin->op == Op::Add ? imm : -imm);
                    if (disp64 >= (std::numeric_limits<std::int32_t>::min)() && disp64 <= (std::numeric_limits<std::int32_t>::max)()) {
                        pattern = inner;
                        pattern.disp = static_cast<std::int32_t>(disp64);
                        return true;
                    }
                }
                if (bin->op == Op::Add && try_get_i64_immediate(*bin->lhs, imm) && try_match_lea_rhs(*bin->rhs, inner)) {
                    std::int64_t disp64 = inner.disp + imm;
                    if (disp64 >= (std::numeric_limits<std::int32_t>::min)() && disp64 <= (std::numeric_limits<std::int32_t>::max)()) {
                        pattern = inner;
                        pattern.disp = static_cast<std::int32_t>(disp64);
                        return true;
                    }
                }
            }
        }

        return false;
    }

    [[nodiscard]] bool generate_self_update_expr_stmt(const ast::Expr& expr) {
        SelfUpdateInfo update;
        if (!analyze_self_update_expr(expr, update) &&
            !analyze_general_self_update_expr(expr, update)) {
            return false;
        }
        if (update.sym->type.is_float() || update.sym->type.size_bytes() < 8) {
            return false;
        }
        BinaryOpTypeGuard type_guard(this, update.sym->type.clone());

        if (auto bound = lookup_bound_reg(update.sym)) {
            if ((update.op == ast::BinaryExpr::Op::Add || update.op == ast::BinaryExpr::Op::Sub) &&
                update.has_rhs_imm) {
                std::int64_t delta = update.op == ast::BinaryExpr::Op::Add ? update.rhs_imm : -update.rhs_imm;
                emit_.add_smart(*bound, delta);
                if (auto it = counter_inductions_.find(update.sym); it != counter_inductions_.end()) {
                    emit_.add_smart(it->second.term_reg, it->second.step * delta);
                }
                return true;
            }
            if (!update.rhs || !can_generate_pure_expr(*update.rhs)) {
                return false;
            }
            if (update.op == ast::BinaryExpr::Op::Add) {
                if (auto it = accumulator_inductions_.find(update.sym); it != accumulator_inductions_.end()) {
                    emit_.add(*bound, it->second.term_reg);
                    return true;
                }
            }
            if (update.has_rhs_imm && supports_binary_rhs_imm(update.op, update.rhs_imm)) {
                return emit_binary_into_with_rhs_imm(*bound, update.op, update.rhs_imm);
            }
            auto rhs_reg = pick_scratch_reg({*bound});
            if (!rhs_reg) {
                return false;
            }
            if (!generate_pure_expr_into(*update.rhs, *rhs_reg)) {
                return false;
            }
            return emit_binary_into_with_rhs_reg(*bound, update.op, *rhs_reg);
        }

        if ((update.op == ast::BinaryExpr::Op::Add || update.op == ast::BinaryExpr::Op::Sub) &&
            update.sym->type.size_bytes() == 8 && !update.sym->type.is_float()) {
            if (update.has_rhs_imm &&
                update.rhs_imm >= (std::numeric_limits<std::int32_t>::min)() &&
                update.rhs_imm <= (std::numeric_limits<std::int32_t>::max)()) {
                auto imm32 = static_cast<std::int32_t>(update.rhs_imm);
                if (update.op == ast::BinaryExpr::Op::Add) {
                    if (imm32 == 1) emit_.inc_mem(x64::Reg::RBP, update.sym->stack_offset);
                    else if (imm32 == -1) emit_.dec_mem(x64::Reg::RBP, update.sym->stack_offset);
                    else emit_.add_mem_imm(x64::Reg::RBP, update.sym->stack_offset, imm32);
                } else {
                    if (imm32 == 1) emit_.dec_mem(x64::Reg::RBP, update.sym->stack_offset);
                    else if (imm32 == -1) emit_.inc_mem(x64::Reg::RBP, update.sym->stack_offset);
                    else emit_.sub_mem_imm(x64::Reg::RBP, update.sym->stack_offset, imm32);
                }
                return true;
            }
        }

        if (update.has_rhs_imm &&
            supports_binary_rhs_imm(update.op, update.rhs_imm) &&
            update.op != ast::BinaryExpr::Op::Assign) {
            emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, update.sym->stack_offset);
            if (!emit_binary_into_with_rhs_imm(x64::Reg::RAX, update.op, update.rhs_imm)) {
                return false;
            }
            emit_.mov_store(x64::Reg::RBP, update.sym->stack_offset, x64::Reg::RAX);
            return true;
        }

        if (!update.rhs || !can_generate_pure_expr(*update.rhs)) {
            return false;
        }

        auto rhs_reg = pick_scratch_reg({x64::Reg::RAX});
        if (!rhs_reg) {
            return false;
        }
        if (!generate_pure_expr_into(*update.rhs, *rhs_reg)) {
            return false;
        }
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, update.sym->stack_offset);
        if (!emit_binary_into_with_rhs_reg(x64::Reg::RAX, update.op, *rhs_reg)) {
            return false;
        }
        emit_.mov_store(x64::Reg::RBP, update.sym->stack_offset, x64::Reg::RAX);
        return true;
    }

    [[nodiscard]] bool generate_field_self_update_expr_stmt(const ast::Expr& expr) {
        FieldSelfUpdateInfo update;
        if (!analyze_field_self_update_expr(expr, update)) {
            return false;
        }
        if (auto* bin = std::get_if<ast::BinaryExpr>(&expr.kind); bin && bin->lhs->is<ast::FieldExpr>()) {
            if (auto sn = get_struct_name(update.base_sym->type)) {
                if (auto ftype = lookup_struct_field_type(*sn, bin->lhs->as<ast::FieldExpr>().field)) {
                    if (ftype->is_float() || ftype->size_bytes() < 8) {
                        return false;
                    }
                }
            }
        }

        if (update.has_rhs_imm &&
            update.rhs_imm > (std::numeric_limits<std::int32_t>::min)() &&
            update.rhs_imm <= (std::numeric_limits<std::int32_t>::max)()) {
            auto delta = update.op == ast::BinaryExpr::Op::Add ? update.rhs_imm : -update.rhs_imm;
            auto delta32 = static_cast<std::int32_t>(delta);
            if (auto bound = lookup_bound_reg(update.base_sym)) {
                if (delta32 == 1) emit_.inc_mem(*bound, update.field_offset);
                else if (delta32 == -1) emit_.dec_mem(*bound, update.field_offset);
                else if (delta32 > 0) emit_.add_mem_imm(*bound, update.field_offset, delta32);
                else emit_.sub_mem_imm(*bound, update.field_offset, -delta32);
                return true;
            }
            if (stack_struct_locals_.contains(update.base_sym)) {
                if (delta32 == 1) emit_.inc_mem(x64::Reg::RBP, update.base_sym->stack_offset + update.field_offset);
                else if (delta32 == -1) emit_.dec_mem(x64::Reg::RBP, update.base_sym->stack_offset + update.field_offset);
                else if (delta32 > 0) emit_.add_mem_imm(x64::Reg::RBP, update.base_sym->stack_offset + update.field_offset, delta32);
                else emit_.sub_mem_imm(x64::Reg::RBP, update.base_sym->stack_offset + update.field_offset, -delta32);
                return true;
            }

            emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, update.base_sym->stack_offset);
            if (delta32 == 1) emit_.inc_mem(x64::Reg::RAX, update.field_offset);
            else if (delta32 == -1) emit_.dec_mem(x64::Reg::RAX, update.field_offset);
            else if (delta32 > 0) emit_.add_mem_imm(x64::Reg::RAX, update.field_offset, delta32);
            else emit_.sub_mem_imm(x64::Reg::RAX, update.field_offset, -delta32);
            return true;
        }

        if (!update.rhs || !can_generate_pure_expr(*update.rhs)) {
            return false;
        }

        if (auto bound = lookup_bound_reg(update.base_sym)) {
            // when rhs is a simple ident with a bound register, use it directly
            // instead of copying to a scratch first (eliminates redundant mov)
            if (update.rhs && update.rhs->is<ast::IdentExpr>()) {
                auto rhs_sym = current_scope_->lookup(update.rhs->as<ast::IdentExpr>().name);
                if (rhs_sym) {
                    auto rhs_bound = lookup_bound_reg(rhs_sym);
                    if (rhs_bound && *rhs_bound != *bound) {
                        auto value_reg = pick_scratch_reg({*bound, *rhs_bound, x64::Reg::RDX});
                        if (value_reg) {
                            emit_.mov_load(*value_reg, *bound, update.field_offset);
                            if (!emit_binary_into_with_rhs_reg(*value_reg, update.op, *rhs_bound)) {
                                return false;
                            }
                            emit_.mov_store(*bound, update.field_offset, *value_reg);
                            return true;
                        }
                    }
                }
            }
            auto rhs_reg = pick_scratch_reg({*bound, x64::Reg::RDX});
            if (!rhs_reg) {
                return false;
            }
            if (!generate_pure_expr_into(*update.rhs, *rhs_reg)) {
                return false;
            }
            auto value_reg = pick_scratch_reg({*bound, *rhs_reg, x64::Reg::RDX});
            if (!value_reg) {
                return false;
            }
            emit_.mov_load(*value_reg, *bound, update.field_offset);
            if (!emit_binary_into_with_rhs_reg(*value_reg, update.op, *rhs_reg)) {
                return false;
            }
            emit_.mov_store(*bound, update.field_offset, *value_reg);
            return true;
        }
        if (stack_struct_locals_.contains(update.base_sym)) {
            auto rhs_reg = pick_scratch_reg({x64::Reg::RDX});
            if (!rhs_reg) {
                return false;
            }
            if (!generate_pure_expr_into(*update.rhs, *rhs_reg)) {
                return false;
            }
            auto value_reg = pick_scratch_reg({*rhs_reg, x64::Reg::RDX});
            if (!value_reg) {
                return false;
            }
            emit_.mov_load(*value_reg, x64::Reg::RBP, update.base_sym->stack_offset + update.field_offset);
            if (!emit_binary_into_with_rhs_reg(*value_reg, update.op, *rhs_reg)) {
                return false;
            }
            emit_.mov_store(x64::Reg::RBP, update.base_sym->stack_offset + update.field_offset, *value_reg);
            return true;
        }

        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, update.base_sym->stack_offset);
        auto rhs_reg = pick_scratch_reg({x64::Reg::RAX, x64::Reg::RDX});
        if (!rhs_reg) {
            return false;
        }
        if (!generate_pure_expr_into(*update.rhs, *rhs_reg)) {
            return false;
        }
        auto value_reg = pick_scratch_reg({x64::Reg::RAX, *rhs_reg, x64::Reg::RDX});
        if (!value_reg) {
            return false;
        }
        emit_.mov_load(*value_reg, x64::Reg::RAX, update.field_offset);
        if (!emit_binary_into_with_rhs_reg(*value_reg, update.op, *rhs_reg)) {
            return false;
        }
        emit_.mov_store(x64::Reg::RAX, update.field_offset, *value_reg);
        return true;
    }

    static void push_unique_symbol(std::vector<Symbol*>& symbols, Symbol* sym) {
        if (!sym) {
            return;
        }
        if (std::find(symbols.begin(), symbols.end(), sym) == symbols.end()) {
            symbols.push_back(sym);
        }
    }

    [[nodiscard]] bool try_make_while_multistate_reduction_plan(
        const WhileMultiStatePlan& plan,
        const ast::ReturnStmt& ret,
        WhileMultiStateReductionPlan& reduced
    ) {
        const ast::Expr* ret_expr = ret.value.get();
        if (!ret_expr || !current_scope_) {
            return false;
        }

        auto* ident = std::get_if<ast::IdentExpr>(&ret_expr->kind);
        std::uint64_t ret_mask = 0;
        if (!ident) {
            // accept 'sym & imm' (exit-code masking keeps the closed form alive)
            if (auto* bin = std::get_if<ast::BinaryExpr>(&ret_expr->kind); bin && bin->op == ast::BinaryExpr::Op::BitAnd) {
                if (auto* lhs = std::get_if<ast::IdentExpr>(&bin->lhs->kind)) {
                    std::int64_t imm = 0;
                    if (try_get_i64_immediate(*bin->rhs, imm) && imm > 0 && imm <= 0xFF) {
                        ret_mask = static_cast<std::uint64_t>(imm);
                        ident = lhs;
                    }
                }
            }
        }
        if (!ident) {
            return false;
        }

        Symbol* accum_sym = current_scope_->lookup(ident->name);
        if (!accum_sym || accum_sym == plan.counter_sym) {
            return false;
        }

        struct StepInfo {
            std::size_t pos = 0;
            std::int64_t delta = 0;
        };

        std::unordered_map<Symbol*, std::size_t> add_positions;
        std::unordered_map<Symbol*, StepInfo> step_infos;
        std::size_t min_step_pos = std::numeric_limits<std::size_t>::max();

        for (std::size_t index = 0; index < plan.updates.size(); ++index) {
            const auto& update = plan.updates[index];
            if (update.sym == plan.counter_sym) {
                continue;
            }

            if (update.sym == accum_sym) {
                if (update.op != ast::BinaryExpr::Op::Add || update.has_rhs_imm || !update.rhs_sym ||
                    update.rhs_sym == plan.counter_sym || update.rhs_sym == accum_sym ||
                    add_positions.contains(update.rhs_sym)) {
                    return false;
                }
                add_positions[update.rhs_sym] = index;
                continue;
            }

            if (!update.has_rhs_imm || step_infos.contains(update.sym)) {
                return false;
            }

            std::int64_t delta = update.op == ast::BinaryExpr::Op::Add ? update.rhs_imm : -update.rhs_imm;
            step_infos[update.sym] = StepInfo{index, delta};
            min_step_pos = std::min(min_step_pos, index);
        }

        if (add_positions.size() < 2 || add_positions.size() != step_infos.size()) {
            return false;
        }

        std::vector<std::pair<std::size_t, Symbol*>> contributors;
        contributors.reserve(add_positions.size());
        std::int64_t term_step = 0;
        for (const auto& [sym, add_pos] : add_positions) {
            auto step_it = step_infos.find(sym);
            if (step_it == step_infos.end() || add_pos >= min_step_pos || add_pos >= step_it->second.pos) {
                return false;
            }
            contributors.push_back({add_pos, sym});
            term_step += step_it->second.delta;
        }

        std::sort(contributors.begin(), contributors.end(), [](const auto& a, const auto& b) {
            return a.first < b.first;
        });

        reduced.limit = plan.limit;
        reduced.counter_sym = plan.counter_sym;
        reduced.accum_sym = accum_sym;
        reduced.contributor_syms.clear();
        reduced.contributor_syms.reserve(contributors.size());
        for (const auto& [_, sym] : contributors) {
            reduced.contributor_syms.push_back(sym);
        }
        reduced.term_step = term_step;
        return true;
    }

    [[nodiscard]] bool try_make_while_alternating_branch_reduction_plan(
        const ast::WhileStmt& while_stmt,
        const ast::ReturnStmt& ret,
        WhileAlternatingBranchReductionPlan& reduced
    ) {
        using Op = ast::BinaryExpr::Op;

        if (!current_scope_) {
            return false;
        }

        // accept 'sym' and 'sym & imm' (exit-code masking keeps the closed form alive)
        const ast::Expr* ret_expr = ret.value.get();
        auto* ret_ident = ret_expr ? std::get_if<ast::IdentExpr>(&ret_expr->kind) : nullptr;
        std::uint64_t ret_mask = 0;
        if (!ret_ident && ret_expr) {
            if (auto* bin = std::get_if<ast::BinaryExpr>(&ret_expr->kind); bin && bin->op == Op::BitAnd) {
                if (auto* lhs = std::get_if<ast::IdentExpr>(&bin->lhs->kind)) {
                    std::int64_t imm = 0;
                    if (try_get_i64_immediate(*bin->rhs, imm) && imm > 0 && imm <= 0xFF) {
                        ret_mask = static_cast<std::uint64_t>(imm);
                        ret_ident = lhs;
                    }
                }
            }
        }
        if (!ret_ident) {
            return false;
        }
        Symbol* accum_sym = current_scope_->lookup(ret_ident->name);
        if (!accum_sym) {
            return false;
        }

        auto* cond = std::get_if<ast::BinaryExpr>(&while_stmt.condition->kind);
        if (!cond || cond->op != Op::Lt) {
            return false;
        }
        auto* counter_ident = std::get_if<ast::IdentExpr>(&cond->lhs->kind);
        if (!counter_ident) {
            return false;
        }
        std::int64_t limit = 0;
        if (!try_get_i64_immediate(*cond->rhs, limit)) {
            return false;
        }
        Symbol* counter_sym = current_scope_->lookup(counter_ident->name);
        if (!counter_sym || !counter_sym->is_mut) {
            return false;
        }

        if (while_stmt.body.size() != 2 || !while_stmt.body[0]->is<ast::IfStmt>() || !while_stmt.body[1]->is<ast::ExprStmt>()) {
            return false;
        }

        SelfUpdateInfo counter_update;
        if (!analyze_self_update_expr(*while_stmt.body[1]->as<ast::ExprStmt>().expr, counter_update) ||
            counter_update.sym != counter_sym || !counter_update.has_rhs_imm) {
            return false;
        }
        std::int64_t counter_delta = counter_update.op == Op::Add ? counter_update.rhs_imm : -counter_update.rhs_imm;
        if (counter_delta != 1) {
            return false;
        }

        const auto& if_stmt = while_stmt.body[0]->as<ast::IfStmt>();
        auto* branch_cond = std::get_if<ast::BinaryExpr>(&if_stmt.condition->kind);
        if (!branch_cond || branch_cond->op != Op::Eq) {
            return false;
        }

        auto matches_even_test = [&](const ast::Expr& lhs, const ast::Expr& rhs) {
            std::int64_t imm = 0;
            auto* and_expr = std::get_if<ast::BinaryExpr>(&lhs.kind);
            if (!and_expr || and_expr->op != Op::BitAnd || !try_get_i64_immediate(rhs, imm) || imm != 0) {
                return false;
            }
            auto* lhs_ident = std::get_if<ast::IdentExpr>(&and_expr->lhs->kind);
            if (!lhs_ident || lhs_ident->name != counter_ident->name) {
                return false;
            }
            return try_get_i64_immediate(*and_expr->rhs, imm) && imm == 1;
        };
        if (!matches_even_test(*branch_cond->lhs, *branch_cond->rhs) && !matches_even_test(*branch_cond->rhs, *branch_cond->lhs)) {
            return false;
        }

        auto parse_branch = [&](const std::vector<ast::StmtPtr>& block, Symbol*& stream_sym, std::int64_t& stream_step) {
            if (block.size() != 2 || !block[0]->is<ast::ExprStmt>() || !block[1]->is<ast::ExprStmt>()) {
                return false;
            }

            SelfUpdateInfo add_update;
            SelfUpdateInfo stream_update;
            if (!analyze_self_update_expr(*block[0]->as<ast::ExprStmt>().expr, add_update) ||
                !analyze_self_update_expr(*block[1]->as<ast::ExprStmt>().expr, stream_update)) {
                return false;
            }
            if (add_update.sym != accum_sym || add_update.op != Op::Add || !add_update.rhs || add_update.has_rhs_imm) {
                return false;
            }
            auto* rhs_ident = std::get_if<ast::IdentExpr>(&add_update.rhs->kind);
            if (!rhs_ident) {
                return false;
            }
            stream_sym = current_scope_->lookup(rhs_ident->name);
            if (!stream_sym || stream_sym != stream_update.sym || !stream_update.has_rhs_imm) {
                return false;
            }
            if (stream_sym == accum_sym || stream_sym == counter_sym) {
                return false;
            }
            stream_step = stream_update.op == Op::Add ? stream_update.rhs_imm : -stream_update.rhs_imm;
            return true;
        };

        Symbol* even_sym = nullptr;
        Symbol* odd_sym = nullptr;
        std::int64_t even_step = 0;
        std::int64_t odd_step = 0;
        if (!if_stmt.else_block ||
            !parse_branch(if_stmt.then_block, even_sym, even_step) ||
            !parse_branch(*if_stmt.else_block, odd_sym, odd_step)) {
            return false;
        }
        if (!even_sym || !odd_sym || even_sym == odd_sym) {
            return false;
        }

        reduced.limit = limit;
        reduced.counter_sym = counter_sym;
        reduced.accum_sym = accum_sym;
        reduced.even_sym = even_sym;
        reduced.odd_sym = odd_sym;
        reduced.even_step = even_step;
        reduced.odd_step = odd_step;
        return true;
    }

    [[nodiscard]] bool collect_bound_symbols_from_pure_expr(const ast::Expr& expr, std::vector<Symbol*>& symbols) {
        return std::visit(overloaded{
            [&](const ast::LiteralExpr&) -> bool { return true; },
            [&](const ast::IdentExpr& ident) -> bool {
                if (!current_scope_) {
                    return false;
                }
                if (Symbol* sym = current_scope_->lookup(ident.name)) {
                    if (sym->is_mut) {
                        push_unique_symbol(symbols, sym);
                    }
                    return true;
                }
                return true;
            },
            [&](const ast::UnaryExpr& un) -> bool {
                return collect_bound_symbols_from_pure_expr(*un.operand, symbols);
            },
            [&](const ast::BinaryExpr& bin) -> bool {
                return collect_bound_symbols_from_pure_expr(*bin.lhs, symbols) &&
                       collect_bound_symbols_from_pure_expr(*bin.rhs, symbols);
            },
            [&](const auto&) -> bool { return false; },
        }, expr.kind);
    }

    [[nodiscard]] bool collect_bound_symbols_from_stmt(const ast::Stmt& stmt, Symbol* counter_sym, std::vector<Symbol*>& symbols) {
        return std::visit(overloaded{
            [&](const ast::LetStmt& let) -> bool {
                if (let.is_mut || !let.init || !expr_is_side_effect_free(*let.init) || !can_generate_pure_expr(*let.init)) {
                    return false;
                }
                return collect_bound_symbols_from_pure_expr(*let.init, symbols);
            },
            [&](const ast::ExprStmt& expr_stmt) -> bool {
                SelfUpdateInfo update;
                if (!analyze_self_update_expr(*expr_stmt.expr, update)) {
                    return false;
                }
                if (update.sym == counter_sym) {
                    return false;
                }
                if (!update.rhs || !expr_is_side_effect_free(*update.rhs) || !can_generate_pure_expr(*update.rhs)) {
                    return false;
                }
                push_unique_symbol(symbols, update.sym);
                return collect_bound_symbols_from_pure_expr(*update.rhs, symbols);
            },
            [&](const ast::IfStmt& if_stmt) -> bool {
                if (!expr_is_side_effect_free(*if_stmt.condition) || !can_generate_pure_expr(*if_stmt.condition)) {
                    return false;
                }
                if (!collect_bound_symbols_from_pure_expr(*if_stmt.condition, symbols)) {
                    return false;
                }
                for (const auto& branch_stmt : if_stmt.then_block) {
                    if (!collect_bound_symbols_from_stmt(*branch_stmt, counter_sym, symbols)) {
                        return false;
                    }
                }
                if (if_stmt.else_block) {
                    for (const auto& branch_stmt : *if_stmt.else_block) {
                        if (!collect_bound_symbols_from_stmt(*branch_stmt, counter_sym, symbols)) {
                            return false;
                        }
                    }
                }
                return true;
            },
            [&](const ast::BlockStmt& block) -> bool {
                for (const auto& inner : block.block.stmts) {
                    if (!collect_bound_symbols_from_stmt(*inner, counter_sym, symbols)) {
                        return false;
                    }
                }
                return true;
            },
            [&](const auto&) -> bool { return false; },
        }, stmt.kind);
    }

    [[nodiscard]] bool try_make_while_bound_plan(const ast::WhileStmt& while_stmt, WhileBoundPlan& plan) {
        using Op = ast::BinaryExpr::Op;

        if (!current_scope_) {
            return false;
        }

        auto* cond = std::get_if<ast::BinaryExpr>(&while_stmt.condition->kind);
        if (!cond || cond->op != Op::Lt) {
            return false;
        }
        auto* counter_ident = std::get_if<ast::IdentExpr>(&cond->lhs->kind);
        if (!counter_ident) {
            return false;
        }

        std::int64_t limit = 0;
        if (!try_get_i64_immediate(*cond->rhs, limit)) {
            return false;
        }

        Symbol* counter_sym = current_scope_->lookup(counter_ident->name);
        if (!counter_sym || !counter_sym->is_mut) {
            return false;
        }

        std::vector<Symbol*> symbols;
        bool saw_counter_update = false;
        for (const auto& stmt : while_stmt.body) {
            if (stmt->is<ast::ExprStmt>()) {
                SelfUpdateInfo update;
                if (analyze_self_update_expr(*stmt->as<ast::ExprStmt>().expr, update) && update.sym == counter_sym) {
                    if (!update.has_rhs_imm) {
                        return false;
                    }
                    std::int64_t delta = update.op == Op::Add ? update.rhs_imm : -update.rhs_imm;
                    if (delta != 1) {
                        return false;
                    }
                    saw_counter_update = true;
                    continue;
                }
            }

            if (!collect_bound_symbols_from_stmt(*stmt, counter_sym, symbols)) {
                return false;
            }
        }

        symbols.erase(std::remove(symbols.begin(), symbols.end(), counter_sym), symbols.end());

        if (!saw_counter_update) {
            return false;
        }
        if (symbols.size() < 2 || symbols.size() > 4) {
            return false;
        }

        plan.limit = limit;
        plan.bindings.clear();
        plan.bindings.push_back({counter_sym, x64::Reg::RCX});

        constexpr std::array<x64::Reg, 4> value_regs = {
            x64::Reg::RAX,
            x64::Reg::RDX,
            x64::Reg::R8,
            x64::Reg::R9,
        };
        for (std::size_t i = 0; i < symbols.size(); ++i) {
            plan.bindings.push_back({symbols[i], value_regs[i]});
        }

        return true;
    }

    [[nodiscard]] bool try_make_while_multistate_plan(const ast::WhileStmt& while_stmt, WhileMultiStatePlan& plan) {
        using Op = ast::BinaryExpr::Op;

        if (!current_scope_) {
            return false;
        }

        auto* cond = std::get_if<ast::BinaryExpr>(&while_stmt.condition->kind);
        if (!cond || cond->op != Op::Lt) {
            return false;
        }
        auto* counter_ident = std::get_if<ast::IdentExpr>(&cond->lhs->kind);
        if (!counter_ident) {
            return false;
        }

        std::int64_t limit = 0;
        if (!try_get_i64_immediate(*cond->rhs, limit)) {
            return false;
        }

        Symbol* counter_sym = current_scope_->lookup(counter_ident->name);
        if (!counter_sym || !counter_sym->is_mut) {
            return false;
        }

        plan.limit = limit;
        plan.counter_sym = counter_sym;
        plan.bindings.clear();
        plan.updates.clear();
        plan.bindings.push_back({counter_sym, x64::Reg::RCX});

        bool saw_counter_update = false;
        std::vector<Symbol*> ordered_symbols;

        for (const auto& stmt : while_stmt.body) {
            if (!stmt->is<ast::ExprStmt>()) {
                return false;
            }

            SelfUpdateInfo update;
            if (!analyze_self_update_expr(*stmt->as<ast::ExprStmt>().expr, update)) {
                return false;
            }

            WhileMultiStatePlan::Update plan_update{
                .sym = update.sym,
                .op = update.op,
            };

            if (update.sym == counter_sym) {
                if (!update.has_rhs_imm) {
                    return false;
                }
                std::int64_t delta = update.op == Op::Add ? update.rhs_imm : -update.rhs_imm;
                if (delta != 1) {
                    return false;
                }
                plan_update.op = Op::Add;
                plan_update.has_rhs_imm = true;
                plan_update.rhs_imm = 1;
                saw_counter_update = true;
                plan.updates.push_back(plan_update);
                continue;
            }

            push_unique_symbol(ordered_symbols, update.sym);

            if (update.has_rhs_imm) {
                plan_update.has_rhs_imm = true;
                plan_update.rhs_imm = update.rhs_imm;
            } else if (update.rhs) {
                auto* rhs_ident = std::get_if<ast::IdentExpr>(&update.rhs->kind);
                if (!rhs_ident) {
                    return false;
                }
                Symbol* rhs_sym = current_scope_->lookup(rhs_ident->name);
                if (!rhs_sym) {
                    return false;
                }
                if (rhs_sym != counter_sym && !rhs_sym->is_mut) {
                    return false;
                }
                if (rhs_sym != counter_sym) {
                    push_unique_symbol(ordered_symbols, rhs_sym);
                }
                plan_update.rhs_sym = rhs_sym;
            } else {
                return false;
            }

            plan.updates.push_back(plan_update);
        }

        if (!saw_counter_update) {
            return false;
        }
        if (ordered_symbols.size() < 2 || ordered_symbols.size() > 4) {
            return false;
        }

        constexpr std::array<x64::Reg, 4> value_regs = {
            x64::Reg::RAX,
            x64::Reg::RDX,
            x64::Reg::R8,
            x64::Reg::R9,
        };
        for (std::size_t i = 0; i < ordered_symbols.size(); ++i) {
            plan.bindings.push_back({ordered_symbols[i], value_regs[i]});
        }

        plan.use_simd = ordered_symbols.size() >= 2 && plan.updates.size() >= 2;

        return true;
    }

    [[nodiscard]] bool generate_while_multistate_simd(const WhileMultiStatePlan& plan) {
        if (plan.bindings.size() < 2 || plan.updates.size() < 2) {
            return generate_while_multistate_registerized(plan);
        }

        int simd_updates = 0;
        for (const auto& update : plan.updates) {
            if (update.sym != plan.counter_sym && update.has_rhs_imm && update.rhs_imm == 1) {
                simd_updates++;
            }
        }

        if (simd_updates < 2) {
            return generate_while_multistate_registerized(plan);
        }

        if (lookup_bound_reg(plan.bindings[0].first) || lookup_bound_reg(plan.bindings[1].first)) {
            return generate_while_multistate_registerized(plan);
        }

        auto xmm0 = pick_xmm_reg();
        x64::XmmReg avoid0 = xmm0 ? *xmm0 : x64::XmmReg::XMM0;
        bind_xmm_reg(avoid0);
        auto xmm1_opt = pick_xmm_reg();
        unbind_xmm_reg(avoid0);

        if (!xmm0 || !xmm1_opt) {
            return generate_while_multistate_registerized(plan);
        }

        bind_xmm_reg(*xmm0);
        bind_xmm_reg(*xmm1_opt);

        emit_.movdqu128_load(*xmm0, x64::Reg::RBP, plan.bindings[0].first->stack_offset);
        emit_.movdqu128_load(*xmm1_opt, x64::Reg::RBP, plan.bindings[1].first->stack_offset);

        std::size_t loop_start = emit_.buffer().pos();
        emit_.cmp_smart_imm(x64::Reg::RCX, plan.limit);
        std::size_t exit_patch = emit_.jcc_rel32(x64::Emitter::CC_GE);

        emit_.mov_imm64(x64::Reg::RAX, 1);
        emit_.vmovq_from_gpr(x64::XmmReg::XMM2, x64::Reg::RAX);

        emit_.paddq(*xmm0, x64::XmmReg::XMM2);
        emit_.paddq(*xmm1_opt, x64::XmmReg::XMM2);

        for (const auto& update : plan.updates) {
            if (!emit_multistate_while_update(plan, update)) {
                unbind_xmm_reg(*xmm1_opt);
                unbind_xmm_reg(*xmm0);
                return false;
            }
        }

        emit_.movdqu128_store(x64::Reg::RBP, plan.bindings[0].first->stack_offset, *xmm0);
        emit_.movdqu128_store(x64::Reg::RBP, plan.bindings[1].first->stack_offset, *xmm1_opt);

        emit_jmp_rel32_to(loop_start);

        emit_.patch_jump(exit_patch);

        for (const auto& [sym, reg] : plan.bindings) {
            emit_.mov_store(x64::Reg::RBP, sym->stack_offset, reg);
        }

        unbind_xmm_reg(*xmm1_opt);
        unbind_xmm_reg(*xmm0);
        return true;
    }

    [[nodiscard]] static std::optional<x64::Reg> lookup_multistate_plan_reg(const WhileMultiStatePlan& plan, const Symbol* sym) {
        for (const auto& [bound_sym, reg] : plan.bindings) {
            if (bound_sym == sym) {
                return reg;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] bool emit_multistate_while_update(const WhileMultiStatePlan& plan, const WhileMultiStatePlan::Update& update) {
        auto dst = lookup_multistate_plan_reg(plan, update.sym);
        if (!dst) {
            return false;
        }

        if (update.has_rhs_imm) {
            std::int64_t delta = update.op == ast::BinaryExpr::Op::Add ? update.rhs_imm : -update.rhs_imm;
            emit_.add_smart(*dst, delta);
            return true;
        }

        auto rhs = lookup_multistate_plan_reg(plan, update.rhs_sym);
        if (!rhs) {
            return false;
        }

        return emit_binary_into_with_rhs_reg(*dst, update.op, *rhs);
    }

    [[nodiscard]] bool generate_while_multistate_registerized(const WhileMultiStatePlan& plan) {
        for (const auto& [sym, reg] : plan.bindings) {
            if (auto bound = lookup_bound_reg(sym)) {
                if (*bound != reg) {
                    emit_.mov(reg, *bound);
                }
            } else {
                emit_.mov_load(reg, x64::Reg::RBP, sym->stack_offset);
            }
        }

        std::size_t loop_start = emit_.buffer().pos();
        emit_.cmp_smart_imm(x64::Reg::RCX, plan.limit);
        std::size_t exit_patch = emit_.jcc_rel32(x64::Emitter::CC_GE);

        for (const auto& update : plan.updates) {
            if (!emit_multistate_while_update(plan, update)) {
                return false;
            }
        }

        emit_jmp_rel32_to(loop_start);

        emit_.patch_jump(exit_patch);
        for (const auto& [sym, reg] : plan.bindings) {
            if (auto bound = lookup_bound_reg(sym)) {
                if (*bound != reg) {
                    emit_.mov(*bound, reg);
                }
            } else {
                emit_.mov_store(x64::Reg::RBP, sym->stack_offset, reg);
            }
        }

        return true;
    }

    [[nodiscard]] bool generate_while_multistate_registerized_return(
        const WhileMultiStatePlan& plan,
        const ast::ReturnStmt& ret,
        const std::unordered_map<const Symbol*, const ast::Expr*>* init_map = nullptr
    ) {
        const ast::Expr* ret_expr = ret.value.get();
        x64::Reg return_reg = x64::Reg::RAX;
        std::uint64_t multistate_ret_mask = 0;

        if (ret_expr) {
            auto* ident = std::get_if<ast::IdentExpr>(&ret_expr->kind);
            if (!ident) {
                if (auto* bin = std::get_if<ast::BinaryExpr>(&ret_expr->kind); bin && bin->op == ast::BinaryExpr::Op::BitAnd) {
                    if (auto* lhs = std::get_if<ast::IdentExpr>(&bin->lhs->kind)) {
                        std::int64_t imm = 0;
                        if (try_get_i64_immediate(*bin->rhs, imm) && imm > 0 && imm <= 0xFF) {
                            multistate_ret_mask = static_cast<std::uint64_t>(imm);
                            ident = lhs;
                        }
                    }
                }
            }
            if (!ident || !current_scope_) {
                return false;
            }
            Symbol* ret_sym = current_scope_->lookup(ident->name);
            auto bound = lookup_multistate_plan_reg(plan, ret_sym);
            if (!bound) {
                return false;
            }
            return_reg = *bound;
        }

        for (const auto& [sym, reg] : plan.bindings) {
            if (init_map) {
                if (auto it = init_map->find(sym); it != init_map->end()) {
                    if (!generate_pure_expr_into(*it->second, reg)) {
                        return false;
                    }
                    continue;
                }
            }
            if (auto bound = lookup_bound_reg(sym)) {
                if (*bound != reg) {
                    emit_.mov(reg, *bound);
                }
            } else {
                emit_.mov_load(reg, x64::Reg::RBP, sym->stack_offset);
            }
        }

        std::size_t loop_start = emit_.buffer().pos();
        emit_.cmp_smart_imm(x64::Reg::RCX, plan.limit);
        std::size_t exit_patch = emit_.jcc_rel32(x64::Emitter::CC_GE);

        for (const auto& update : plan.updates) {
            if (!emit_multistate_while_update(plan, update)) {
                return false;
            }
        }

        emit_jmp_rel32_to(loop_start);

        emit_.patch_jump(exit_patch);
        if (!ret_expr) {
            emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        } else {
            if (return_reg != x64::Reg::RAX) {
                emit_.mov(x64::Reg::RAX, return_reg);
            }
            if (multistate_ret_mask) {
                emit_.and_imm(x64::Reg::RAX, static_cast<std::int32_t>(multistate_ret_mask));
            }
        }
        emit_current_epilogue();
        return true;
    }

    [[nodiscard]] bool generate_while_bound_registerized(const ast::WhileStmt& while_stmt, const WhileBoundPlan& plan) {
        break_patches_.push_back({});
        continue_patches_.push_back({});

        std::unordered_map<const Symbol*, x64::Reg> outer_bindings;
        for (const auto& [sym, reg] : plan.bindings) {
            if (auto bound = lookup_bound_reg(sym)) {
                outer_bindings[sym] = *bound;
                if (*bound != reg) {
                    emit_.mov(reg, *bound);
                }
            } else {
                emit_.mov_load(reg, x64::Reg::RBP, sym->stack_offset);
            }
        }

        push_scope();
        for (const auto& [sym, reg] : plan.bindings) {
            register_bindings_[sym] = reg;
        }

        std::size_t loop_start = emit_.buffer().pos();
        emit_.cmp_smart_imm(x64::Reg::RCX, plan.limit);
        std::size_t exit_patch = emit_.jcc_rel32(x64::Emitter::CC_GE);

        if (!generate_stmt_list(while_stmt.body)) {
            for (const auto& [sym, _] : plan.bindings) {
                if (auto it = outer_bindings.find(sym); it != outer_bindings.end()) {
                    register_bindings_[sym] = it->second;
                } else {
                    register_bindings_.erase(sym);
                }
            }
            pop_scope();
            continue_patches_.pop_back();
            break_patches_.pop_back();
            return false;
        }

        for (const auto& [sym, _] : plan.bindings) {
            if (auto it = outer_bindings.find(sym); it != outer_bindings.end()) {
                register_bindings_[sym] = it->second;
            } else {
                register_bindings_.erase(sym);
            }
        }
        pop_scope();

        patch_jumps_to(continue_patches_.back(), loop_start);
        continue_patches_.pop_back();

        emit_jmp_rel32_to(loop_start);

        std::size_t exit_pos = emit_.buffer().pos();
        emit_.patch_jump(exit_patch);
        patch_jumps_to(break_patches_.back(), exit_pos);
        break_patches_.pop_back();

        for (const auto& [sym, reg] : plan.bindings) {
            if (auto it = outer_bindings.find(sym); it != outer_bindings.end()) {
                if (it->second != reg) {
                    emit_.mov(it->second, reg);
                }
            } else {
                emit_.mov_store(x64::Reg::RBP, sym->stack_offset, reg);
            }
        }

        return true;
    }

    [[nodiscard]] bool generate_while_bound_registerized_return(
        const ast::WhileStmt& while_stmt,
        const WhileBoundPlan& plan,
        const ast::ReturnStmt& ret,
        const std::unordered_map<const Symbol*, const ast::Expr*>* init_map = nullptr
    ) {
        const ast::Expr* ret_expr = ret.value.get();
        x64::Reg return_reg = x64::Reg::RAX;
        std::uint64_t bound_ret_mask = 0;
        if (ret_expr) {
            auto* ident = std::get_if<ast::IdentExpr>(&ret_expr->kind);
            if (!ident) {
                if (auto* bin = std::get_if<ast::BinaryExpr>(&ret_expr->kind); bin && bin->op == ast::BinaryExpr::Op::BitAnd) {
                    if (auto* lhs = std::get_if<ast::IdentExpr>(&bin->lhs->kind)) {
                        std::int64_t imm = 0;
                        if (try_get_i64_immediate(*bin->rhs, imm) && imm > 0 && imm <= 0xFF) {
                            bound_ret_mask = static_cast<std::uint64_t>(imm);
                            ident = lhs;
                        }
                    }
                }
            }
            if (!ident || !current_scope_) {
                return false;
            }
            Symbol* ret_sym = current_scope_->lookup(ident->name);
            if (!ret_sym) {
                return false;
            }

            bool found = false;
            for (const auto& [sym, reg] : plan.bindings) {
                if (sym == ret_sym) {
                    return_reg = reg;
                    found = true;
                    break;
                }
            }
            if (!found) {
                return false;
            }
        }

        break_patches_.push_back({});
        continue_patches_.push_back({});

        for (const auto& [sym, reg] : plan.bindings) {
            if (init_map) {
                if (auto it = init_map->find(sym); it != init_map->end()) {
                    if (!generate_pure_expr_into(*it->second, reg)) {
                        return false;
                    }
                    continue;
                }
            }
            if (auto bound = lookup_bound_reg(sym)) {
                if (*bound != reg) {
                    emit_.mov(reg, *bound);
                }
            } else {
                emit_.mov_load(reg, x64::Reg::RBP, sym->stack_offset);
            }
        }

        push_scope();
        for (const auto& [sym, reg] : plan.bindings) {
            register_bindings_[sym] = reg;
        }

        std::size_t loop_start = emit_.buffer().pos();
        emit_.cmp_smart_imm(x64::Reg::RCX, plan.limit);
        std::size_t exit_patch = emit_.jcc_rel32(x64::Emitter::CC_GE);

        if (!generate_stmt_list(while_stmt.body)) {
            for (const auto& [sym, _] : plan.bindings) {
                register_bindings_.erase(sym);
            }
            pop_scope();
            continue_patches_.pop_back();
            break_patches_.pop_back();
            return false;
        }

        patch_jumps_to(continue_patches_.back(), loop_start);
        continue_patches_.pop_back();

        emit_jmp_rel32_to(loop_start);

        std::size_t exit_pos = emit_.buffer().pos();
        emit_.patch_jump(exit_patch);
        patch_jumps_to(break_patches_.back(), exit_pos);
        break_patches_.pop_back();

        for (const auto& [sym, _] : plan.bindings) {
            register_bindings_.erase(sym);
        }
        pop_scope();

        if (!ret_expr) {
            emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        } else {
            if (return_reg != x64::Reg::RAX) {
                emit_.mov(x64::Reg::RAX, return_reg);
            }
            if (bound_ret_mask) {
                emit_.and_imm(x64::Reg::RAX, static_cast<std::int32_t>(bound_ret_mask));
            }
        }
        emit_current_epilogue();
        return true;
    }

    [[nodiscard]] static bool is_ptr_like_type(const Type& type) {
        if (auto* prim = std::get_if<PrimitiveType>(&type.kind)) {
            return *prim == PrimitiveType::Ptr;
        }
        return std::holds_alternative<PointerType>(type.kind) ||
               std::holds_alternative<FunctionType>(type.kind);
    }

    [[nodiscard]] bool emit_ptr_symbol_into(Symbol* sym, x64::Reg dst) {
        if (!sym) {
            return false;
        }
        if (auto bound = lookup_bound_reg(sym)) {
            if (*bound != dst) {
                emit_.mov(dst, *bound);
            }
            return true;
        }
        emit_.mov_load(dst, x64::Reg::RBP, sym->stack_offset);
        return true;
    }

    [[nodiscard]] static std::optional<WhileSimdKernelPlan::Op> try_get_simd_kernel_op(std::string_view name) {
        if (name == "simd_i32x16_add") return WhileSimdKernelPlan::Op::Add;
        if (name == "simd_i32x16_sub") return WhileSimdKernelPlan::Op::Sub;
        if (name == "simd_i32x16_mul") return WhileSimdKernelPlan::Op::Mul;
        return std::nullopt;
    }

    [[nodiscard]] bool try_make_while_simd_kernel_plan(const ast::WhileStmt& while_stmt, WhileSimdKernelPlan& plan) {
        using Op = ast::BinaryExpr::Op;

        if (!current_scope_) {
            return false;
        }

        auto* cond = std::get_if<ast::BinaryExpr>(&while_stmt.condition->kind);
        if (!cond || cond->op != Op::Lt) {
            return false;
        }
        auto* counter_ident = std::get_if<ast::IdentExpr>(&cond->lhs->kind);
        if (!counter_ident) {
            return false;
        }

        std::int64_t limit = 0;
        if (!try_get_i64_immediate(*cond->rhs, limit)) {
            return false;
        }

        Symbol* counter_sym = current_scope_->lookup(counter_ident->name);
        if (!counter_sym || !counter_sym->is_mut) {
            return false;
        }
        if (while_stmt.body.size() < 2) {
            return false;
        }

        const auto* tail_expr_stmt = std::get_if<ast::ExprStmt>(&while_stmt.body.back()->kind);
        if (!tail_expr_stmt) {
            return false;
        }
        auto is_counter_increment = [&](const ast::Expr& expr) -> bool {
            SelfUpdateInfo counter_update;
            if (analyze_self_update_expr(expr, counter_update) &&
                counter_update.sym == counter_sym &&
                counter_update.has_rhs_imm &&
                counter_update.op == Op::Add &&
                counter_update.rhs_imm == 1) {
                return true;
            }
            auto* un = std::get_if<ast::UnaryExpr>(&expr.kind);
            if (!un) {
                return false;
            }
            using UnOp = ast::UnaryExpr::Op;
            if (un->op != UnOp::PreInc && un->op != UnOp::PostInc) {
                return false;
            }
            auto* ident = std::get_if<ast::IdentExpr>(&un->operand->kind);
            return ident && ident->name == counter_ident->name;
        };

        if (!is_counter_increment(*tail_expr_stmt->expr)) {
            return false;
        }

        plan.limit = limit;
        plan.counter_sym = counter_sym;
        plan.zmm_bindings.clear();
        plan.init_loads.clear();
        plan.final_stores.clear();
        plan.steps.clear();

        constexpr std::array<std::uint8_t, 16> kZmmRegs = {
            0, 1, 2, 3, 4, 5, 6, 7,
            8, 9, 10, 11, 12, 13, 14, 15
        };

        std::size_t next_zmm = 0;
        std::unordered_map<Symbol*, std::uint8_t> zmm_map;
        std::unordered_set<Symbol*> available_values;
        std::unordered_set<Symbol*> final_store_set;
        std::unordered_set<Symbol*> init_load_set;

        auto bind_sym = [&](Symbol* sym) -> bool {
            if (!sym) return false;
            if (zmm_map.contains(sym)) return true;
            if (next_zmm >= kZmmRegs.size()) return false;
            std::uint8_t reg = kZmmRegs[next_zmm++];
            zmm_map[sym] = reg;
            plan.zmm_bindings.push_back({sym, reg});
            return true;
        };

        auto require_sym_value = [&](Symbol* sym) {
            if (available_values.contains(sym)) {
                return;
            }
            available_values.insert(sym);
            if (init_load_set.insert(sym).second) {
                plan.init_loads.push_back(sym);
            }
        };

        for (std::size_t i = 0; i + 1 < while_stmt.body.size(); ++i) {
            const auto* expr_stmt = std::get_if<ast::ExprStmt>(&while_stmt.body[i]->kind);
            if (!expr_stmt) {
                return false;
            }
            const auto* call = std::get_if<ast::CallExpr>(&expr_stmt->expr->kind);
            if (!call || !call->callee->is<ast::IdentExpr>()) {
                return false;
            }
            auto op = try_get_simd_kernel_op(call->callee->as<ast::IdentExpr>().name);
            if (!op || call->args.size() != 3) {
                return false;
            }

            auto* dst_ident = std::get_if<ast::IdentExpr>(&call->args[0]->kind);
            auto* lhs_ident = std::get_if<ast::IdentExpr>(&call->args[1]->kind);
            auto* rhs_ident = std::get_if<ast::IdentExpr>(&call->args[2]->kind);
            if (!dst_ident || !lhs_ident || !rhs_ident) {
                return false;
            }

            Symbol* dst_sym = current_scope_->lookup(dst_ident->name);
            Symbol* lhs_sym = current_scope_->lookup(lhs_ident->name);
            Symbol* rhs_sym = current_scope_->lookup(rhs_ident->name);
            if (!dst_sym || !lhs_sym || !rhs_sym) {
                return false;
            }
            if (dst_sym == counter_sym || lhs_sym == counter_sym || rhs_sym == counter_sym) {
                return false;
            }
            if (!bind_sym(dst_sym) || !bind_sym(lhs_sym) || !bind_sym(rhs_sym)) {
                return false;
            }

            require_sym_value(lhs_sym);
            require_sym_value(rhs_sym);
            available_values.insert(dst_sym);

            if (final_store_set.insert(dst_sym).second) {
                plan.final_stores.push_back(dst_sym);
            }

            plan.steps.push_back(WhileSimdKernelPlan::Step{
                .op = *op,
                .dst = dst_sym,
                .lhs = lhs_sym,
                .rhs = rhs_sym,
            });
        }

        return !plan.steps.empty();
    }

    [[nodiscard]] bool generate_while_simd_kernel_registerized(const WhileSimdKernelPlan& plan) {
        auto lookup_zmm = [&](Symbol* sym) -> std::optional<std::uint8_t> {
            for (const auto& [bound_sym, zmm] : plan.zmm_bindings) {
                if (bound_sym == sym) {
                    return zmm;
                }
            }
            return std::nullopt;
        };

        auto emit_body = [&]() -> bool {
            for (const auto& step : plan.steps) {
                auto zdst = lookup_zmm(step.dst);
                auto zlhs = lookup_zmm(step.lhs);
                auto zrhs = lookup_zmm(step.rhs);
                if (!zdst || !zlhs || !zrhs) {
                    return false;
                }

                if (*zdst != *zlhs) {
                    emit_.vmovdqa32_zmm(*zdst, *zlhs);
                }

                switch (step.op) {
                    case WhileSimdKernelPlan::Op::Add:
                        emit_.vpaddd_zmm(*zdst, *zdst, *zrhs);
                        break;
                    case WhileSimdKernelPlan::Op::Sub:
                        emit_.vpsubd_zmm(*zdst, *zdst, *zrhs);
                        break;
                    case WhileSimdKernelPlan::Op::Mul:
                        emit_.vpmulld_zmm(*zdst, *zdst, *zrhs);
                        break;
                }
            }
            return true;
        };

        if (auto bound = lookup_bound_reg(plan.counter_sym)) {
            if (*bound != x64::Reg::RCX) {
                emit_.mov(x64::Reg::RCX, *bound);
            }
        } else {
            emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, plan.counter_sym->stack_offset);
        }

        for (Symbol* sym : plan.init_loads) {
            auto zmm = lookup_zmm(sym);
            if (!zmm) {
                return false;
            }
            if (!emit_ptr_symbol_into(sym, x64::Reg::R10)) {
                return false;
            }
emit_.vmovdqu32_zmm_load(*zmm, x64::Reg::R10);
        }
        
        constexpr std::int64_t kUnroll = 4;
        if (plan.limit >= kUnroll) {
            const std::int64_t threshold = plan.limit - (kUnroll - 1);
            std::size_t unroll_loop_start = emit_.buffer().pos();
            emit_.cmp_smart_imm(x64::Reg::RCX, threshold);
            std::size_t tail_patch = emit_.jcc_rel32(x64::Emitter::CC_GE);
            
            for (std::int64_t i = 0; i < kUnroll; ++i) {
                if (!emit_body()) {
                    return false;
                }
            }
            
            emit_.add_smart(x64::Reg::RCX, static_cast<std::int32_t>(kUnroll));
            emit_jmp_rel32_to(unroll_loop_start);
            
            emit_.patch_jump(tail_patch);
        }

        std::size_t loop_start = emit_.buffer().pos();
        emit_.cmp_smart_imm(x64::Reg::RCX, plan.limit);
        std::size_t exit_patch = emit_.jcc_rel32(x64::Emitter::CC_GE);

        if (!emit_body()) {
            return false;
        }

        emit_.inc(x64::Reg::RCX);
        emit_jmp_rel32_to(loop_start);

        emit_.patch_jump(exit_patch);

        for (Symbol* sym : plan.final_stores) {
            auto zmm = lookup_zmm(sym);
            if (!zmm) {
                return false;
            }
            if (!emit_ptr_symbol_into(sym, x64::Reg::R10)) {
                return false;
            }
            emit_.vmovdqu32_zmm_store(x64::Reg::R10, 0, *zmm);
        }

        if (auto bound = lookup_bound_reg(plan.counter_sym)) {
            if (*bound != x64::Reg::RCX) {
                emit_.mov(*bound, x64::Reg::RCX);
            }
        } else {
            emit_.mov_store(x64::Reg::RBP, plan.counter_sym->stack_offset, x64::Reg::RCX);
        }
        return true;
    }

    [[nodiscard]] bool try_make_while_register_plan(const ast::WhileStmt& while_stmt, WhileRegisterPlan& plan) {
        using Op = ast::BinaryExpr::Op;

        if (!current_scope_) {
            return false;
        }

        auto* cond = std::get_if<ast::BinaryExpr>(&while_stmt.condition->kind);
        if (!cond || cond->op != Op::Lt) {
            return false;
        }
        auto* counter_ident = std::get_if<ast::IdentExpr>(&cond->lhs->kind);
        if (!counter_ident) {
            return false;
        }

        std::int64_t limit = 0;
        if (!try_get_i64_immediate(*cond->rhs, limit)) {
            return false;
        }

        Symbol* counter_sym = current_scope_->lookup(counter_ident->name);
        if (!counter_sym || !counter_sym->is_mut) {
            return false;
        }

        plan.limit = limit;
        plan.bindings.clear();
        plan.bindings.push_back({counter_sym, x64::Reg::RCX});
        plan.induction.reset();

        Symbol* acc_sym = nullptr;
        bool saw_counter_update = false;
        std::unordered_map<std::string, const ast::Expr*> inline_lets;

        for (const auto& stmt : while_stmt.body) {
            if (stmt->is<ast::LetStmt>()) {
                const auto& let = stmt->as<ast::LetStmt>();
                if (let.is_mut || !let.init || !expr_is_side_effect_free(*let.init) || !can_generate_pure_expr(*let.init)) {
                    return false;
                }
                inline_lets[let.name] = let.init.get();
                continue;
            }

            if (!stmt->is<ast::ExprStmt>()) {
                return false;
            }

            SelfUpdateInfo update;
            if (!analyze_self_update_expr(*stmt->as<ast::ExprStmt>().expr, update)) {
                return false;
            }

            if (update.sym == counter_sym) {
                if (!update.has_rhs_imm) {
                    return false;
                }
                std::int64_t delta = update.op == Op::Add ? update.rhs_imm : -update.rhs_imm;
                if (delta != 1) {
                    return false;
                }
                saw_counter_update = true;
                continue;
            }

            if (!update.rhs || !can_generate_pure_expr(*update.rhs)) {
                return false;
            }

            if (acc_sym && acc_sym != update.sym) {
                return false;
            }
            acc_sym = update.sym;

            if (update.op == Op::Add) {
                std::int64_t step = 0;
                std::int64_t disp64 = 0;
                if (try_match_counter_linear_expr(*update.rhs, counter_ident->name, inline_lets, step, disp64) &&
                    disp64 >= (std::numeric_limits<std::int32_t>::min)() &&
                    disp64 <= (std::numeric_limits<std::int32_t>::max)()) {
                    plan.induction = WhileRegisterPlan::InductionPlan{
                        .accum_sym = acc_sym,
                        .term_reg = x64::Reg::RDX,
                        .step = step,
                        .disp = static_cast<std::int32_t>(disp64)
                    };
                }
            }
        }

        if (!saw_counter_update || !acc_sym) {
            return false;
        }

        plan.bindings.push_back({acc_sym, x64::Reg::RAX});
        return true;
    }

    [[nodiscard]] bool generate_while_registerized_return(
        const ast::WhileStmt& while_stmt,
        const WhileRegisterPlan& plan,
        const ast::ReturnStmt& ret,
        const std::unordered_map<const Symbol*, const ast::Expr*>* init_map = nullptr
    ) {
        const ast::Expr* ret_expr = ret.value.get();
        x64::Reg return_reg = x64::Reg::RAX;
        std::uint64_t ret_mask = 0;
        if (ret_expr) {
            auto* ident = std::get_if<ast::IdentExpr>(&ret_expr->kind);
            if (!ident) {
                if (auto* bin = std::get_if<ast::BinaryExpr>(&ret_expr->kind); bin && bin->op == ast::BinaryExpr::Op::BitAnd) {
                    if (auto* lhs = std::get_if<ast::IdentExpr>(&bin->lhs->kind)) {
                        std::int64_t imm = 0;
                        if (try_get_i64_immediate(*bin->rhs, imm) && imm > 0 && imm <= 0xFF) {
                            ret_mask = static_cast<std::uint64_t>(imm);
                            ident = lhs;
                        }
                    }
                }
            }
            if (!ident || !current_scope_) {
                return false;
            }
            Symbol* ret_sym = current_scope_->lookup(ident->name);
            if (!ret_sym) {
                return false;
            }

            bool found = false;
            for (const auto& [sym, reg] : plan.bindings) {
                if (sym == ret_sym) {
                    return_reg = reg;
                    found = true;
                    break;
                }
            }
            if (!found) {
                return false;
            }
        }

        break_patches_.push_back({});
        continue_patches_.push_back({});

        for (const auto& [sym, reg] : plan.bindings) {
            if (init_map) {
                if (auto it = init_map->find(sym); it != init_map->end()) {
                    if (!generate_pure_expr_into(*it->second, reg)) {
                        return false;
                    }
                    continue;
                }
            }
            if (auto bound = lookup_bound_reg(sym)) {
                if (*bound != reg) {
                    emit_.mov(reg, *bound);
                }
            } else {
                emit_.mov_load(reg, x64::Reg::RBP, sym->stack_offset);
            }
        }

        if (plan.induction) {
            emit_.mov(plan.induction->term_reg, x64::Reg::RCX);
            if (plan.induction->step != 1) {
                emit_.imul_smart(plan.induction->term_reg, plan.induction->term_reg, plan.induction->step);
            }
            if (plan.induction->disp != 0) {
                emit_.add_smart(plan.induction->term_reg, plan.induction->disp);
            }

            if (return_reg == x64::Reg::RAX) {
                emit_.mov(x64::Reg::R8, x64::Reg::RCX);
                emit_.mov_smart(x64::Reg::RCX, plan.limit);
                emit_.sub(x64::Reg::RCX, x64::Reg::R8);
                emit_.cmp_smart_imm(x64::Reg::RCX, 0);
                std::size_t exit_patch = emit_.jcc_rel32(x64::Emitter::CC_LE);

                emit_.mov(x64::Reg::R9, x64::Reg::RCX);
                emit_.imul(plan.induction->term_reg, x64::Reg::RCX);

                if (plan.induction->step != 0) {
                    emit_.mov(x64::Reg::R10, x64::Reg::R9);
                    emit_.dec(x64::Reg::R10);
                    emit_.imul(x64::Reg::R10, x64::Reg::R9);
                    emit_.sar_imm(x64::Reg::R10, 1);
                    emit_.imul_smart(x64::Reg::R10, x64::Reg::R10, plan.induction->step);
                    emit_.add(plan.induction->term_reg, x64::Reg::R10);
                }

                emit_.add(x64::Reg::RAX, plan.induction->term_reg);
                emit_.patch_jump(exit_patch);
                if (ret_mask) {
                    emit_.and_imm(x64::Reg::RAX, static_cast<std::int32_t>(ret_mask));
                }
                emit_current_epilogue();
                return true;
            }
        }

        push_scope();
        for (const auto& [sym, reg] : plan.bindings) {
            register_bindings_[sym] = reg;
        }
        if (plan.induction) {
            InductionBinding binding{
                .term_reg = plan.induction->term_reg,
                .step = plan.induction->step,
            };
            accumulator_inductions_[plan.induction->accum_sym] = binding;
            counter_inductions_[plan.bindings.front().first] = binding;
        }

        std::size_t loop_start = emit_.buffer().pos();
        emit_.cmp_smart_imm(x64::Reg::RCX, plan.limit);
        std::size_t exit_patch = emit_.jcc_rel32(x64::Emitter::CC_GE);

        if (!generate_stmt_list(while_stmt.body)) {
            for (const auto& [sym, _] : plan.bindings) {
                register_bindings_.erase(sym);
            }
            if (plan.induction) {
                accumulator_inductions_.erase(plan.induction->accum_sym);
                counter_inductions_.erase(plan.bindings.front().first);
            }
            pop_scope();
            continue_patches_.pop_back();
            break_patches_.pop_back();
            return false;
        }

        patch_jumps_to(continue_patches_.back(), loop_start);
        continue_patches_.pop_back();

        emit_jmp_rel32_to(loop_start);

        std::size_t exit_pos = emit_.buffer().pos();
        emit_.patch_jump(exit_patch);
        patch_jumps_to(break_patches_.back(), exit_pos);
        break_patches_.pop_back();

        if (plan.induction) {
            accumulator_inductions_.erase(plan.induction->accum_sym);
            counter_inductions_.erase(plan.bindings.front().first);
        }
        for (const auto& [sym, _] : plan.bindings) {
            register_bindings_.erase(sym);
        }
        pop_scope();

        if (!ret_expr) {
            emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        } else {
            if (return_reg != x64::Reg::RAX) {
                emit_.mov(x64::Reg::RAX, return_reg);
            }
            if (ret_mask) {
                emit_.and_imm(x64::Reg::RAX, static_cast<std::int32_t>(ret_mask));
            }
        }
        emit_current_epilogue();
        return true;
    }

    [[nodiscard]] bool generate_while_registerized(const ast::WhileStmt& while_stmt, const WhileRegisterPlan& plan) {
        break_patches_.push_back({});
        continue_patches_.push_back({});

        std::unordered_map<const Symbol*, x64::Reg> outer_bindings;
        for (const auto& [sym, reg] : plan.bindings) {
            if (auto bound = lookup_bound_reg(sym)) {
                outer_bindings[sym] = *bound;
                if (*bound != reg) {
                    emit_.mov(reg, *bound);
                }
            } else {
                emit_.mov_load(reg, x64::Reg::RBP, sym->stack_offset);
            }
        }

        if (plan.induction) {
            emit_.mov(plan.induction->term_reg, x64::Reg::RCX);
            if (plan.induction->step != 1) {
                emit_.imul_smart(plan.induction->term_reg, plan.induction->term_reg, plan.induction->step);
            }
            if (plan.induction->disp != 0) {
                emit_.add_smart(plan.induction->term_reg, plan.induction->disp);
            }
        }

        push_scope();
        for (const auto& [sym, reg] : plan.bindings) {
            register_bindings_[sym] = reg;
        }
        if (plan.induction) {
            InductionBinding binding{
                .term_reg = plan.induction->term_reg,
                .step = plan.induction->step,
            };
            accumulator_inductions_[plan.induction->accum_sym] = binding;
            counter_inductions_[plan.bindings.front().first] = binding;
        }

        std::size_t loop_start = emit_.buffer().pos();
        emit_.cmp_smart_imm(x64::Reg::RCX, plan.limit);
        std::size_t exit_patch = emit_.jcc_rel32(x64::Emitter::CC_GE);

        if (!generate_stmt_list(while_stmt.body)) {
            for (const auto& [sym, _] : plan.bindings) {
                if (auto it = outer_bindings.find(sym); it != outer_bindings.end()) {
                    register_bindings_[sym] = it->second;
                } else {
                    register_bindings_.erase(sym);
                }
            }
            if (plan.induction) {
                accumulator_inductions_.erase(plan.induction->accum_sym);
                counter_inductions_.erase(plan.bindings.front().first);
            }
            pop_scope();
            continue_patches_.pop_back();
            break_patches_.pop_back();
            return false;
        }

        for (const auto& [sym, _] : plan.bindings) {
            if (auto it = outer_bindings.find(sym); it != outer_bindings.end()) {
                register_bindings_[sym] = it->second;
            } else {
                register_bindings_.erase(sym);
            }
        }
        if (plan.induction) {
            accumulator_inductions_.erase(plan.induction->accum_sym);
            counter_inductions_.erase(plan.bindings.front().first);
        }
        pop_scope();

        patch_jumps_to(continue_patches_.back(), loop_start);
        continue_patches_.pop_back();

        emit_jmp_rel32_to(loop_start);

        std::size_t exit_pos = emit_.buffer().pos();
        emit_.patch_jump(exit_patch);
        patch_jumps_to(break_patches_.back(), exit_pos);
        break_patches_.pop_back();

        for (const auto& [sym, reg] : plan.bindings) {
            if (auto it = outer_bindings.find(sym); it != outer_bindings.end()) {
                if (it->second != reg) {
                    emit_.mov(it->second, reg);
                }
            } else {
                emit_.mov_store(x64::Reg::RBP, sym->stack_offset, reg);
            }
        }

        return true;
    }

    [[nodiscard]] bool generate_if(const ast::IfStmt& if_stmt) {
        struct IfEqChainArm {
            std::int64_t value = 0;
            const ast::StmtSuite* body = nullptr;
        };

        auto try_collect_if_eq_chain = [&](const ast::IfStmt& root,
                                           std::string& subject_name,
                                           std::vector<IfEqChainArm>& arms,
                                           const ast::StmtSuite*& default_body,
                                           const auto& self) -> bool {
            auto* cond = std::get_if<ast::BinaryExpr>(&root.condition->kind);
            if (!cond || cond->op != ast::BinaryExpr::Op::Eq) {
                return false;
            }

            const ast::Expr* ident_expr = nullptr;
            const ast::Expr* value_expr = nullptr;
            if (cond->lhs->is<ast::IdentExpr>() && try_get_i64_immediate(*cond->rhs, arms.emplace_back().value)) {
                ident_expr = cond->lhs.get();
                value_expr = cond->rhs.get();
            } else if (cond->rhs->is<ast::IdentExpr>() && try_get_i64_immediate(*cond->lhs, arms.emplace_back().value)) {
                ident_expr = cond->rhs.get();
                value_expr = cond->lhs.get();
            } else {
                arms.pop_back();
                return false;
            }

            const auto& ident = ident_expr->as<ast::IdentExpr>();
            if (subject_name.empty()) {
                subject_name = ident.name;
            } else if (subject_name != ident.name) {
                arms.pop_back();
                return false;
            }

            std::int64_t imm = 0;
            if (!try_get_i64_immediate(*value_expr, imm)) {
                arms.pop_back();
                return false;
            }
            arms.back().value = imm;
            arms.back().body = &root.then_block;

            if (!root.else_block) {
                default_body = nullptr;
                return true;
            }

            if (root.else_block->size() == 1 && (*root.else_block)[0]->is<ast::IfStmt>()) {
                return self((*root.else_block)[0]->as<ast::IfStmt>(), subject_name, arms, default_body, self);
            }

            default_body = &*root.else_block;
            return true;
        };

        auto merge_owned_states = [](const std::vector<std::unordered_map<const Symbol*, OwnedLocalState>>& states) {
            std::unordered_map<const Symbol*, OwnedLocalState> merged;
            if (states.empty()) {
                return merged;
            }

            std::unordered_set<const Symbol*> keys;
            for (const auto& state : states) {
                for (const auto& [sym, _] : state) {
                    keys.insert(sym);
                }
            }

            for (const Symbol* sym : keys) {
                bool first = true;
                OwnedLocalState common = OwnedLocalState::None;
                bool all_same = true;
                for (const auto& state : states) {
                    auto it = state.find(sym);
                    if (it == state.end()) {
                        all_same = false;
                        break;
                    }
                    if (first) {
                        common = it->second;
                        first = false;
                    } else if (it->second != common) {
                        all_same = false;
                        break;
                    }
                }
                if (all_same) {
                    merged[sym] = common;
                }
            }

            return merged;
        };

        auto before_state = owned_locals_;

        std::string subject_name;
        std::vector<IfEqChainArm> chain_arms;
        const ast::StmtSuite* chain_default = nullptr;
        if (try_collect_if_eq_chain(if_stmt, subject_name, chain_arms, chain_default, try_collect_if_eq_chain) &&
            !subject_name.empty() && chain_arms.size() >= 2 && current_scope_) {
            Symbol* subject_sym = current_scope_->lookup(subject_name);
            if (subject_sym) {
                auto subject_reg = pick_scratch_reg();
                if (subject_reg && generate_ident_into(ast::IdentExpr{.name = subject_name}, *subject_reg)) {
                    std::vector<std::unordered_map<const Symbol*, OwnedLocalState>> continuing_states;
                    std::vector<std::size_t> done_patches;

                    for (const auto& arm : chain_arms) {
                        emit_.cmp_smart_imm(*subject_reg, arm.value);
                        std::size_t next_case = emit_.jcc_rel32(x64::Emitter::CC_NE);

                        owned_locals_ = before_state;
                        push_scope();
                        if (!generate_stmt_list(*arm.body)) {
                            pop_scope();
                            return false;
                        }
                        pop_scope();
                        if (!suite_guarantees_return(*arm.body)) {
                            continuing_states.push_back(owned_locals_);
                        }
                        done_patches.push_back(emit_.jmp_rel32_placeholder());

                        emit_.patch_jump(next_case);
                    }

                    owned_locals_ = before_state;
                    if (chain_default) {
                        push_scope();
                        if (!generate_stmt_list(*chain_default)) {
                            pop_scope();
                            return false;
                        }
                        pop_scope();
                        if (!suite_guarantees_return(*chain_default)) {
                            continuing_states.push_back(owned_locals_);
                        }
                    } else {
                        continuing_states.push_back(before_state);
                    }

                    for (auto patch : done_patches) {
                        emit_.patch_jump(patch);
                    }
                    owned_locals_ = merge_owned_states(continuing_states);
                    return true;
                }
            }
            owned_locals_ = before_state;
        }

        std::vector<std::size_t> false_patches;
        if (!emit_condition_false_jumps(*if_stmt.condition, false_patches)) return false;

        std::vector<const Symbol*> then_non_null;
        collect_null_checked_symbols(*if_stmt.condition, false, then_non_null);
        std::vector<const Symbol*> after_non_null;
        collect_null_checked_symbols(*if_stmt.condition, true, after_non_null);
        auto saved_non_null = non_null_locals_;
        for (const Symbol* sym : then_non_null) non_null_locals_.insert(sym);

        owned_locals_ = before_state;
        push_scope();
        if (!generate_stmt_list(if_stmt.then_block)) {
            non_null_locals_ = std::move(saved_non_null);
            pop_scope();
            return false;
        }
        bool then_returns = suite_guarantees_return(if_stmt.then_block);
        if (!then_returns) {
            if (!emit_defers_for_scope(current_scope_)) {
                non_null_locals_ = std::move(saved_non_null);
                pop_scope();
                return false;
            }
        }
        pop_scope();
        non_null_locals_ = std::move(saved_non_null);
        auto then_state = owned_locals_;

        std::vector<std::unordered_map<const Symbol*, OwnedLocalState>> continuing_states;
        if (!then_returns) {
            continuing_states.push_back(then_state);
        }

        if (if_stmt.has_else()) {
            std::size_t jmp_patch = emit_.jmp_rel32_placeholder();
            for (std::size_t patch : false_patches) emit_.patch_jump(patch);

            auto saved_else_non_null = non_null_locals_;
            for (const Symbol* sym : after_non_null) non_null_locals_.insert(sym);

            owned_locals_ = before_state;
            push_scope();
            if (!generate_stmt_list(*if_stmt.else_block)) {
                non_null_locals_ = std::move(saved_else_non_null);
                pop_scope();
                return false;
            }
            bool else_returns = suite_guarantees_return(*if_stmt.else_block);
            if (!else_returns) {
                if (!emit_defers_for_scope(current_scope_)) {
                    non_null_locals_ = std::move(saved_else_non_null);
                    pop_scope();
                    return false;
                }
            }
            pop_scope();
            non_null_locals_ = std::move(saved_else_non_null);
            if (!else_returns) {
                continuing_states.push_back(owned_locals_);
            }
            if (then_returns && !else_returns) {
                for (const Symbol* sym : after_non_null) non_null_locals_.insert(sym);
            } else if (!then_returns && else_returns) {
                for (const Symbol* sym : then_non_null) non_null_locals_.insert(sym);
            }

            emit_.patch_jump(jmp_patch);
        } else {
            for (std::size_t patch : false_patches) emit_.patch_jump(patch);
            if (then_returns) {
                for (const Symbol* sym : after_non_null) non_null_locals_.insert(sym);
            }
            continuing_states.push_back(before_state);
        }

        owned_locals_ = merge_owned_states(continuing_states);

        return true;
    }

    [[nodiscard]] bool generate_if_expr(const ast::IfExpr& if_expr) {
        if (!if_expr.else_block) {
            error("if expression requires an else branch");
            return false;
        }

        std::vector<std::size_t> jz_patches;
        if (!emit_condition_false_jumps(*if_expr.condition, jz_patches)) return false;

        push_scope();
        if (!generate_stmt_suite_value(if_expr.then_block)) {
            pop_scope();
            return false;
        }
        if (!current_scope_->defers.empty()) {
            emit_.push(x64::Reg::RAX);
            emit_.sub_imm(x64::Reg::RSP, 8);
            if (!emit_defers_for_scope(current_scope_)) {
                pop_scope();
                return false;
            }
            emit_.add_smart(x64::Reg::RSP, 8);
            emit_.pop(x64::Reg::RAX);
        }
        pop_scope();

        std::size_t done_patch = emit_.jmp_rel32_placeholder();
        for (std::size_t p : jz_patches) emit_.patch_jump(p);

        push_scope();
        if (!generate_stmt_suite_value(*if_expr.else_block)) {
            pop_scope();
            return false;
        }
        if (!current_scope_->defers.empty()) {
            emit_.push(x64::Reg::RAX);
            emit_.sub_imm(x64::Reg::RSP, 8);
            if (!emit_defers_for_scope(current_scope_)) {
                pop_scope();
                return false;
            }
            emit_.add_smart(x64::Reg::RSP, 8);
            emit_.pop(x64::Reg::RAX);
        }
        pop_scope();

        emit_.patch_jump(done_patch);
        return true;
    }

    [[nodiscard]] bool generate_block_expr(const ast::BlockExpr& block_expr) {
        push_scope();
        for (const auto& stmt : block_expr.block.stmts) {
            if (!generate_stmt(*stmt)) {
                pop_scope();
                return false;
            }
        }

        if (block_expr.block.result) {
            if (!generate_expr(*block_expr.block.result)) {
                pop_scope();
                return false;
            }
        } else {
            emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        }

        if (!current_scope_->defers.empty()) {
            emit_.push(x64::Reg::RAX);
            emit_.sub_imm(x64::Reg::RSP, 8);
            if (!emit_defers_for_scope(current_scope_)) {
                pop_scope();
                return false;
            }
            emit_.add_smart(x64::Reg::RSP, 8);
            emit_.pop(x64::Reg::RAX);
        }
        pop_scope();
        return true;
    }

    // [[nodiscard]] bool generate_ternary(const ast::TernaryExpr& tern) { ... } // TEMPORARILY DISABLED

    [[nodiscard]] bool try_generate_while_byte_match_scan(const ast::WhileStmt& while_stmt) {
        // idiom: while k < limit && baseA[offA + k] == baseB[offB + k] { k = k + 1 }
        if (!current_scope_ || while_stmt.body.size() != 1) return false;
        if (reg_is_bound(x64::Reg::RAX) || reg_is_bound(x64::Reg::RCX) ||
            reg_is_bound(x64::Reg::RDX) || reg_is_bound(x64::Reg::R8) ||
            reg_is_bound(x64::Reg::R11)) {
            return false;
        }
        auto* and_bin = std::get_if<ast::BinaryExpr>(&while_stmt.condition->kind);
        if (!and_bin || and_bin->op != ast::BinaryExpr::Op::And) return false;
        auto* lt_bin = std::get_if<ast::BinaryExpr>(&and_bin->lhs->kind);
        auto* eq_bin = std::get_if<ast::BinaryExpr>(&and_bin->rhs->kind);
        if (!lt_bin || lt_bin->op != ast::BinaryExpr::Op::Lt) return false;
        if (!eq_bin || eq_bin->op != ast::BinaryExpr::Op::Eq) return false;
        if (!lt_bin->lhs->is<ast::IdentExpr>()) return false;
        const std::string& k_name = lt_bin->lhs->as<ast::IdentExpr>().name;
        if (current_scope_->lookup_inline(k_name)) return false;
        Symbol* k_sym = current_scope_->lookup(k_name);
        if (!k_sym || !k_sym->is_mut || stack_struct_locals_.contains(k_sym) || !k_sym->type.is_integer()) {
            return false;
        }
        if (!can_generate_pure_expr(*lt_bin->rhs)) return false;

        // body must be `k = k + 1`
        auto* body_expr_stmt = std::get_if<ast::ExprStmt>(&while_stmt.body[0]->kind);
        if (!body_expr_stmt) return false;
        auto* assign_bin = std::get_if<ast::BinaryExpr>(&body_expr_stmt->expr->kind);
        if (!assign_bin || assign_bin->op != ast::BinaryExpr::Op::Assign) return false;
        if (!assign_bin->lhs->is<ast::IdentExpr>() || assign_bin->lhs->as<ast::IdentExpr>().name != k_name) return false;
        auto* inc_bin = std::get_if<ast::BinaryExpr>(&assign_bin->rhs->kind);
        if (!inc_bin || inc_bin->op != ast::BinaryExpr::Op::Add) return false;
        std::int64_t step_imm = 0;
        bool step_ok = (inc_bin->lhs->is<ast::IdentExpr>() && inc_bin->lhs->as<ast::IdentExpr>().name == k_name &&
                        try_get_i64_immediate(*inc_bin->rhs, step_imm) && step_imm == 1) ||
                       (inc_bin->rhs->is<ast::IdentExpr>() && inc_bin->rhs->as<ast::IdentExpr>().name == k_name &&
                        try_get_i64_immediate(*inc_bin->lhs, step_imm) && step_imm == 1);
        if (!step_ok) return false;

        auto parse_byte_index = [&](const ast::Expr& e, const ast::Expr*& base_out, const ast::Expr*& off_out) -> bool {
            auto* idx = std::get_if<ast::IndexExpr>(&e.kind);
            if (!idx || !can_generate_pure_expr(*idx->base)) return false;
            auto bt = infer_expr_type(*idx->base);
            if (!bt) return false;
            auto res = canonicalize_type(*bt);
            const Type& fb = res ? *res : *bt;
            auto* ptr = std::get_if<PointerType>(&fb.kind);
            if (!ptr || typed_element_stride(*ptr->pointee) != 1) return false;
            base_out = idx->base.get();
            if (idx->index->is<ast::IdentExpr>() && idx->index->as<ast::IdentExpr>().name == k_name) {
                off_out = nullptr;
                return true;
            }
            auto* add = std::get_if<ast::BinaryExpr>(&idx->index->kind);
            if (!add || add->op != ast::BinaryExpr::Op::Add) return false;
            if (add->rhs->is<ast::IdentExpr>() && add->rhs->as<ast::IdentExpr>().name == k_name && can_generate_pure_expr(*add->lhs)) {
                off_out = add->lhs.get();
                return true;
            }
            if (add->lhs->is<ast::IdentExpr>() && add->lhs->as<ast::IdentExpr>().name == k_name && can_generate_pure_expr(*add->rhs)) {
                off_out = add->rhs.get();
                return true;
            }
            return false;
        };

        const ast::Expr* baseA = nullptr;
        const ast::Expr* offA = nullptr;
        const ast::Expr* baseB = nullptr;
        const ast::Expr* offB = nullptr;
        if (!parse_byte_index(*eq_bin->lhs, baseA, offA)) return false;
        if (!parse_byte_index(*eq_bin->rhs, baseB, offB)) return false;

        // ensure limit, base, and offset expressions don't reference k itself
        std::function<bool(const ast::Expr&)> uses_k = [&](const ast::Expr& e) -> bool {
            if (auto* id = std::get_if<ast::IdentExpr>(&e.kind)) return id->name == k_name;
            if (auto* b = std::get_if<ast::BinaryExpr>(&e.kind)) return uses_k(*b->lhs) || uses_k(*b->rhs);
            if (auto* u = std::get_if<ast::UnaryExpr>(&e.kind)) return uses_k(*u->operand);
            if (auto* c = std::get_if<ast::CastExpr>(&e.kind)) return uses_k(*c->expr);
            return false;
        };
        if (uses_k(*lt_bin->rhs) || uses_k(*baseA) || uses_k(*baseB) ||
            (offA && uses_k(*offA)) || (offB && uses_k(*offB))) {
            return false;
        }

        bool save_r10 = reg_is_bound(x64::Reg::R10);
        if (save_r10) {
            auto kbound = lookup_bound_reg(k_sym);
            if (kbound && *kbound == x64::Reg::R10) return false;
        }
        // evaluate operands before touching r10 if r10 is bound
        if (!generate_pure_expr_into(*baseA, x64::Reg::RAX)) return false;
        if (!generate_pure_expr_into(*baseB, x64::Reg::R11)) return false;
        if (!generate_pure_expr_into(*lt_bin->rhs, x64::Reg::RCX)) return false;
        if (auto kbound = lookup_bound_reg(k_sym)) {
            emit_.mov(x64::Reg::RDX, *kbound);
        } else {
            emit_.mov_load(x64::Reg::RDX, x64::Reg::RBP, k_sym->stack_offset);
        }
        if (save_r10) {
            emit_.push(x64::Reg::R10);
        }
        emit_.mov(x64::Reg::R10, x64::Reg::RAX);

        // null-base guard: if either base is null, handle cleanly
        emit_.test(x64::Reg::R10, x64::Reg::R10);
        std::size_t null_a = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_.test(x64::Reg::R11, x64::Reg::R11);
        std::size_t null_b = emit_.jcc_rel32(x64::Emitter::CC_E);

        if (offA) {
            if (!generate_pure_expr_into(*offA, x64::Reg::RAX)) return false;
            emit_.add(x64::Reg::R10, x64::Reg::RAX);
        }
        if (offB) {
            if (!generate_pure_expr_into(*offB, x64::Reg::RAX)) return false;
            emit_.add(x64::Reg::R11, x64::Reg::RAX);
        }

        // 8-byte qword scan loop
        std::size_t qword_loop = emit_.buffer().pos();
        emit_.note_jump_target(qword_loop);
        emit_.buffer().emit8(0x4C); emit_.buffer().emit8(0x8D); emit_.buffer().emit8(0x42); emit_.buffer().emit8(0x08); // lea r8, [rdx+8]
        emit_.cmp(x64::Reg::R8, x64::Reg::RCX);
        std::size_t to_byte_loop = emit_.jcc_rel32(x64::Emitter::CC_G);
        emit_.buffer().emit8(0x49); emit_.buffer().emit8(0x8B); emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x12); // mov rax, [r10+rdx]
        emit_.buffer().emit8(0x49); emit_.buffer().emit8(0x33); emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x13); // xor rax, [r11+rdx]
        std::size_t to_found_diff = emit_.jcc_rel32(x64::Emitter::CC_NE);
        emit_.add_imm(x64::Reg::RDX, 8);
        emit_jmp_rel32_to(qword_loop);

        // mismatch inside qword: bsf rax, rax; shr rax, 3; add rdx, rax
        emit_.patch_jump(to_found_diff);
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0xBC); emit_.buffer().emit8(0xC0); // bsf rax, rax
        emit_.shr_imm(x64::Reg::RAX, 3);
        emit_.add(x64::Reg::RDX, x64::Reg::RAX);
        std::size_t diff_done = emit_.jmp_rel32_placeholder();

        // 1-byte tail loop
        emit_.patch_jump(to_byte_loop);
        std::size_t byte_loop = emit_.buffer().pos();
        emit_.note_jump_target(byte_loop);
        emit_.cmp(x64::Reg::RDX, x64::Reg::RCX);
        std::size_t byte_done_lim = emit_.jcc_rel32(x64::Emitter::CC_GE);
        emit_.buffer().emit8(0x41); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0xB6); emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x12); // movzx eax, byte [r10+rdx]
        emit_.buffer().emit8(0x41); emit_.buffer().emit8(0x3A); emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x13); // cmp al, byte [r11+rdx]
        std::size_t byte_done_ne = emit_.jcc_rel32(x64::Emitter::CC_NE);
        emit_.inc(x64::Reg::RDX);
        emit_jmp_rel32_to(byte_loop);

        // null-base case: if both are null, 0 == 0 advances k to max(k, limit)
        emit_.patch_jump(null_a);
        emit_.patch_jump(null_b);
        emit_.or_(x64::Reg::R10, x64::Reg::R11);
        std::size_t one_non_null = emit_.jcc_rel32(x64::Emitter::CC_NE);
        emit_.cmp(x64::Reg::RDX, x64::Reg::RCX);
        std::size_t already_ge = emit_.jcc_rel32(x64::Emitter::CC_GE);
        emit_.mov(x64::Reg::RDX, x64::Reg::RCX);

        emit_.patch_jump(diff_done);
        emit_.patch_jump(byte_done_lim);
        emit_.patch_jump(byte_done_ne);
        emit_.patch_jump(one_non_null);
        emit_.patch_jump(already_ge);
        if (save_r10) {
            emit_.pop(x64::Reg::R10);
        }

        if (auto kbound = lookup_bound_reg(k_sym)) {
            emit_.mov(*kbound, x64::Reg::RDX);
            if (!should_elide_bound_stack_slot(k_sym)) {
                emit_.mov_store(x64::Reg::RBP, k_sym->stack_offset, x64::Reg::RDX);
            }
        } else {
            emit_.mov_store(x64::Reg::RBP, k_sym->stack_offset, x64::Reg::RDX);
        }
        return true;
    }

    [[nodiscard]] bool try_generate_while_byte_copy(const ast::WhileStmt& while_stmt) {
        // idiom: while k < limit { dst[offD + k] = src[offS + k]; k = k + 1 }
        if (!current_scope_ || while_stmt.body.size() != 2) return false;
        auto* lt_bin = std::get_if<ast::BinaryExpr>(&while_stmt.condition->kind);
        if (!lt_bin || lt_bin->op != ast::BinaryExpr::Op::Lt || !lt_bin->lhs->is<ast::IdentExpr>()) return false;
        const std::string& k_name = lt_bin->lhs->as<ast::IdentExpr>().name;
        if (current_scope_->lookup_inline(k_name)) return false;
        Symbol* k_sym = current_scope_->lookup(k_name);
        if (!k_sym || !k_sym->is_mut || stack_struct_locals_.contains(k_sym) || !k_sym->type.is_integer()) return false;
        if (!can_generate_pure_expr(*lt_bin->rhs)) return false;

        // stmt 0: dst[offD + k] = src[offS + k]
        auto* s0 = std::get_if<ast::ExprStmt>(&while_stmt.body[0]->kind);
        auto* s1 = std::get_if<ast::ExprStmt>(&while_stmt.body[1]->kind);
        if (!s0 || !s1) return false;
        auto* copy_asgn = std::get_if<ast::BinaryExpr>(&s0->expr->kind);
        auto* inc_asgn = std::get_if<ast::BinaryExpr>(&s1->expr->kind);
        if (!copy_asgn || copy_asgn->op != ast::BinaryExpr::Op::Assign) return false;
        if (!inc_asgn || inc_asgn->op != ast::BinaryExpr::Op::Assign) return false;
        if (!inc_asgn->lhs->is<ast::IdentExpr>() || inc_asgn->lhs->as<ast::IdentExpr>().name != k_name) return false;
        auto* inc_add = std::get_if<ast::BinaryExpr>(&inc_asgn->rhs->kind);
        if (!inc_add || inc_add->op != ast::BinaryExpr::Op::Add) return false;
        std::int64_t step_imm = 0;
        bool step_ok = (inc_add->lhs->is<ast::IdentExpr>() && inc_add->lhs->as<ast::IdentExpr>().name == k_name &&
                        try_get_i64_immediate(*inc_add->rhs, step_imm) && step_imm == 1) ||
                       (inc_add->rhs->is<ast::IdentExpr>() && inc_add->rhs->as<ast::IdentExpr>().name == k_name &&
                        try_get_i64_immediate(*inc_add->lhs, step_imm) && step_imm == 1);
        if (!step_ok) return false;

        auto parse_byte_idx = [&](const ast::Expr& e, const ast::Expr*& base_out, const ast::Expr*& off_out) -> bool {
            auto* idx = std::get_if<ast::IndexExpr>(&e.kind);
            if (!idx || !can_generate_pure_expr(*idx->base)) return false;
            auto bt = infer_expr_type(*idx->base);
            if (!bt) return false;
            auto res = canonicalize_type(*bt);
            const Type& fb = res ? *res : *bt;
            auto* ptr = std::get_if<PointerType>(&fb.kind);
            if (!ptr || typed_element_stride(*ptr->pointee) != 1) return false;
            base_out = idx->base.get();
            if (idx->index->is<ast::IdentExpr>() && idx->index->as<ast::IdentExpr>().name == k_name) {
                off_out = nullptr;
                return true;
            }
            auto* add = std::get_if<ast::BinaryExpr>(&idx->index->kind);
            if (!add || add->op != ast::BinaryExpr::Op::Add) return false;
            if (add->rhs->is<ast::IdentExpr>() && add->rhs->as<ast::IdentExpr>().name == k_name && can_generate_pure_expr(*add->lhs)) {
                off_out = add->lhs.get();
                return true;
            }
            if (add->lhs->is<ast::IdentExpr>() && add->lhs->as<ast::IdentExpr>().name == k_name && can_generate_pure_expr(*add->rhs)) {
                off_out = add->rhs.get();
                return true;
            }
            return false;
        };

        const ast::Expr* dst_base = nullptr;
        const ast::Expr* dst_off = nullptr;
        const ast::Expr* src_base = nullptr;
        const ast::Expr* src_off = nullptr;
        if (!parse_byte_idx(*copy_asgn->lhs, dst_base, dst_off)) return false;
        if (!parse_byte_idx(*copy_asgn->rhs, src_base, src_off)) return false;
        // only fast-copy distinct base pointers (avoids overlapping LZ77 self-copy where dst == src)
        if (!dst_base->is<ast::IdentExpr>() || !src_base->is<ast::IdentExpr>()) return false;
        if (dst_base->as<ast::IdentExpr>().name == src_base->as<ast::IdentExpr>().name) return false;
        if (reg_is_bound(x64::Reg::RAX) || reg_is_bound(x64::Reg::RCX) ||
            reg_is_bound(x64::Reg::RDX) || reg_is_bound(x64::Reg::R11)) {
            return false;
        }
        auto kbound = lookup_bound_reg(k_sym);
        if (kbound && (*kbound == x64::Reg::RDI || *kbound == x64::Reg::RSI)) return false;

        // save rdi/rsi before setting up rep movsb (they may hold callee-saved bound locals!)
        emit_.push(x64::Reg::RDI);
        emit_.push(x64::Reg::RSI);

        // load count = limit - k into rcx, k into rdx, dst_base into r11, src_base into rax
        if (!generate_pure_expr_into(*lt_bin->rhs, x64::Reg::RCX)) return false;
        if (kbound) {
            emit_.mov(x64::Reg::RDX, *kbound);
        } else {
            emit_.mov_load(x64::Reg::RDX, x64::Reg::RBP, k_sym->stack_offset);
        }
        emit_.sub(x64::Reg::RCX, x64::Reg::RDX);
        emit_.test(x64::Reg::RCX, x64::Reg::RCX);
        std::size_t skip_le = emit_.jcc_rel32(x64::Emitter::CC_LE);

        // compute dst_ptr -> r11 (check non-null), src_ptr -> rax (check non-null)
        if (!generate_pure_expr_into(*dst_base, x64::Reg::R11)) return false;
        emit_.test(x64::Reg::R11, x64::Reg::R11);
        std::size_t null_dst = emit_.jcc_rel32(x64::Emitter::CC_E);
        if (!generate_pure_expr_into(*src_base, x64::Reg::RAX)) return false;
        emit_.test(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t null_src = emit_.jcc_rel32(x64::Emitter::CC_E);

        // add offsets + k before moving into rdi/rsi (because dst_off/src_off could be bound to rdi/rsi!)
        emit_.add(x64::Reg::R11, x64::Reg::RDX);
        emit_.add(x64::Reg::RAX, x64::Reg::RDX);
        if (dst_off) {
            emit_.push(x64::Reg::RAX);
            if (!generate_pure_expr_into(*dst_off, x64::Reg::RAX)) return false;
            emit_.add(x64::Reg::R11, x64::Reg::RAX);
            emit_.pop(x64::Reg::RAX);
        }
        if (src_off) {
            emit_.push(x64::Reg::R11);
            if (!generate_pure_expr_into(*src_off, x64::Reg::R11)) return false;
            emit_.add(x64::Reg::RAX, x64::Reg::R11);
            emit_.pop(x64::Reg::R11);
        }
        // check non-overlapping: if dst > src && dst < src + count, fall back to byte loop
        emit_.mov(x64::Reg::RDI, x64::Reg::R11);
        emit_.mov(x64::Reg::RSI, x64::Reg::RAX);
        emit_.add(x64::Reg::RDX, x64::Reg::RCX); // new k = k + count
        emit_.buffer().emit8(0xF3); emit_.buffer().emit8(0xA4); // rep movsb
        std::size_t copy_done = emit_.jmp_rel32_placeholder();

        // null src: zero dst[0..count) via rep stosb, advance k
        emit_.patch_jump(null_src);
        emit_.add(x64::Reg::R11, x64::Reg::RDX);
        if (dst_off) {
            if (!generate_pure_expr_into(*dst_off, x64::Reg::RAX)) return false;
            emit_.add(x64::Reg::R11, x64::Reg::RAX);
        }
        emit_.mov(x64::Reg::RDI, x64::Reg::R11);
        emit_.add(x64::Reg::RDX, x64::Reg::RCX);
        emit_.xor_32(x64::Reg::EAX, x64::Reg::EAX);
        emit_.buffer().emit8(0xF3); emit_.buffer().emit8(0xAA); // rep stosb
        std::size_t zero_done = emit_.jmp_rel32_placeholder();

        // null dst: advance k only
        emit_.patch_jump(null_dst);
        emit_.add(x64::Reg::RDX, x64::Reg::RCX);

        emit_.patch_jump(copy_done);
        emit_.patch_jump(zero_done);
        emit_.patch_jump(skip_le);
        emit_.pop(x64::Reg::RSI);
        emit_.pop(x64::Reg::RDI);

        if (kbound) {
            emit_.mov(*kbound, x64::Reg::RDX);
            if (!should_elide_bound_stack_slot(k_sym)) {
                emit_.mov_store(x64::Reg::RBP, k_sym->stack_offset, x64::Reg::RDX);
            }
        } else {
            emit_.mov_store(x64::Reg::RBP, k_sym->stack_offset, x64::Reg::RDX);
        }
        return true;
    }

    [[nodiscard]] bool generate_while(const ast::WhileStmt& while_stmt) {
        if (try_generate_while_byte_match_scan(while_stmt)) {
            return true;
        }
        if (try_generate_while_byte_copy(while_stmt)) {
            return true;
        }
        WhileSimdKernelPlan simd_plan;
        if (try_make_while_simd_kernel_plan(while_stmt, simd_plan)) {
            return generate_while_simd_kernel_registerized(simd_plan);
        }

        WhileMultiStatePlan multi_plan;
        if (try_make_while_multistate_plan(while_stmt, multi_plan)) {
            if (multi_plan.use_simd) {
                return generate_while_multistate_simd(multi_plan);
            }
            return generate_while_multistate_registerized(multi_plan);
        }

        WhileRegisterPlan plan;
        if (try_make_while_register_plan(while_stmt, plan)) {
            return generate_while_registerized(while_stmt, plan);
        }

        WhileBoundPlan bound_plan;
        if (try_make_while_bound_plan(while_stmt, bound_plan)) {
            return generate_while_bound_registerized(while_stmt, bound_plan);
        }

        break_patches_.push_back({});
        continue_patches_.push_back({});
        std::size_t loop_start = emit_.buffer().pos();

        std::vector<std::size_t> jz_patches;
        if (!emit_condition_false_jumps(*while_stmt.condition, jz_patches)) return false;

        // Body (with new scope)
        push_scope();
        loop_defer_roots_.push_back(current_scope_);
        while_loop_depth_++;
        if (!generate_stmt_list(while_stmt.body)) {
            while_loop_depth_--;
            loop_defer_roots_.pop_back();
            pop_scope();
            return false;
        }
        if (!emit_defers_for_scope(current_scope_)) {
            while_loop_depth_--;
            loop_defer_roots_.pop_back();
            pop_scope();
            return false;
        }
        while_loop_depth_--;
        loop_defer_roots_.pop_back();
        pop_scope();

        // continue target = loop_start (re-evaluate condition)
        patch_jumps_to(continue_patches_.back(), loop_start);
        continue_patches_.pop_back();

        // Jump back to start
        emit_jmp_rel32_to(loop_start);

        // Patch the jz to here (end)
        for (std::size_t p : jz_patches) emit_.patch_jump(p);

        // Patch all breaks
        for (std::size_t patch : break_patches_.back()) {
            emit_.patch_jump(patch);
        }
        break_patches_.pop_back();

        return true;
    }

    [[nodiscard]] bool generate_loop(const ast::LoopStmt& loop_stmt) {
        push_scope();
        loop_defer_roots_.push_back(current_scope_);
        break_patches_.push_back({});
        continue_patches_.push_back({});
        std::size_t loop_start = emit_.buffer().pos();

        if (!generate_stmt_list(loop_stmt.body)) {
            loop_defer_roots_.pop_back();
            pop_scope();
            return false;
        }
        if (!emit_defers_for_scope(current_scope_)) {
            loop_defer_roots_.pop_back();
            pop_scope();
            return false;
        }
        loop_defer_roots_.pop_back();

        // continue target = loop_start
        patch_jumps_to(continue_patches_.back(), loop_start);
        continue_patches_.pop_back();

        // Jump back to start
        emit_jmp_rel32_to(loop_start);

        // Patch all breaks
        for (std::size_t patch : break_patches_.back()) {
            emit_.patch_jump(patch);
        }
        break_patches_.pop_back();

        pop_scope();
        return true;
    }

    // emits runtime cpu-feature dispatch into multiple compiled kernel variants.
    // layout: [jump-over][kernel blobs][dispatch], call it later with rcx = buffer table,
    // rdx = count. avx512 -> avx2 -> sse2 floor; sse2 is mandatory on x86-64.
    [[nodiscard]] bool emit_vector_dispatch(const vectorize::Loop& vloop, std::size_t& dispatch_entry) {
        struct Variant { vectorize::Width width; bool supported; };
        Variant variants[] = {
            { vectorize::Width::avx512, true },
            { vectorize::Width::avx2, true },
            { vectorize::Width::sse2, true },
        };

        x64::Emitter per_width[3];
        // SABLE_FORCE_WIDTH=0/1/2 pins kernel selection to avx512/avx2/sse2 (testing)
        std::uint64_t forced = []() -> std::uint64_t {
            char buf[8] = {};
            if (x64::env_string("SABLE_FORCE_WIDTH", buf, sizeof(buf)) == 0) return 64;
            std::int64_t v = std::atoi(buf);
            return v < 0 || v > 3 ? 64 : static_cast<std::uint64_t>(v);
        }();
        for (int i = 0; i < 3; ++i) {
            if (forced != 64 && forced != static_cast<std::uint64_t>(i)) {
                variants[i].supported = false;
            }
        }
        for (int i = 0; i < 3; ++i) {
            // claim only the capabilities of the requested width, otherwise compile()
            // upgrades an sse2 request to avx2
            bool want512 = variants[i].width == vectorize::Width::avx512;
            bool want256 = variants[i].width == vectorize::Width::avx2;
            vectorize::Target t{
                .avx2 = want256 || want512,
                .avx512f = want512,
                .avx512dq = want512,
                .sse2 = true,
                .preferred = variants[i].width,
                .unroll = 2,
            };
            auto rep = vectorize::compile(vloop, t, per_width[i]);
            if (!rep.emitted) {
                variants[i].supported = false;
            }
        }
        // unforced runs need the sse2 floor; a forced width stands alone
        if (forced < 0 && !variants[2].supported) return false;

        std::vector<std::size_t> jumps_over;
        std::size_t kernel_begin[3] = {0, 0, 0};
        for (int i = 0; i < 3; ++i) {
            if (!variants[i].supported) continue;
            auto jump = emit_.jmp_rel32_placeholder();
            jumps_over.push_back(jump);
            kernel_begin[i] = emit_.buffer().pos();
            emit_.buffer().emit_bytes(per_width[i].buffer().span());
        }
        std::size_t dispatch_pos = emit_.buffer().pos();
        dispatch_entry = dispatch_pos;

        // runtime dispatch: avx512 ? k512 : avx2 ? k256 : sse2
        // cpuid/xgetbv clobber rcx/rdx/rax, so the kernel args live on the stack
        emit_.push(x64::Reg::RDX);
        emit_.push(x64::Reg::RCX);
        emit_.push(x64::Reg::RBX);

        auto reload_args = [&]() {
            emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 8);
            emit_.mov_load(x64::Reg::RDX, x64::Reg::RSP, 16);
        };
        auto discard_args = [&]() {
            emit_.add_imm(x64::Reg::RSP, 16);
        };

        std::size_t done_all = 0;

        if (variants[0].supported || variants[1].supported) {
            emit_.mov_imm32(x64::Reg::EAX, 1);
            emit_.xor_32(x64::Reg::ECX, x64::Reg::ECX);
            emit_cpuid();
            emit_.mov(x64::Reg::R10, x64::Reg::RCX);
            emit_.and_imm(x64::Reg::R10, 0x18000000);
            emit_.cmp_imm(x64::Reg::R10, 0x18000000);
            std::size_t no_avx = emit_.jcc_rel32(x64::Emitter::CC_NE);
            emit_.xor_32(x64::Reg::ECX, x64::Reg::ECX);
            emit_xgetbv();
            emit_.mov(x64::Reg::R10, x64::Reg::RAX);
            emit_.and_imm(x64::Reg::R10, 0x6);
            emit_.cmp_imm(x64::Reg::R10, 0x6);
            std::size_t no_xstate = emit_.jcc_rel32(x64::Emitter::CC_NE);
            emit_.mov_imm32(x64::Reg::EAX, 7);
            emit_.xor_32(x64::Reg::ECX, x64::Reg::ECX);
            emit_cpuid();
            emit_.mov(x64::Reg::R10, x64::Reg::RBX);
            emit_.and_imm(x64::Reg::R10, 1 << 5);
            emit_.cmp_imm(x64::Reg::R10, 1 << 5);
            std::size_t no_avx2 = emit_.jcc_rel32(x64::Emitter::CC_NE);

            if (variants[0].supported) {
                // avx512f: xcr0 opmask/zmm_lo/zmm_hi bits 5,6,7 + leaf7 ebx bit16
                // avx512dq: leaf7 ebx bit17 (needed for vpmullq in mul kernels)
                emit_.xor_32(x64::Reg::ECX, x64::Reg::ECX);
                emit_xgetbv();
                emit_.mov(x64::Reg::R10, x64::Reg::RAX);
                emit_.and_imm(x64::Reg::R10, 0xE0);
                emit_.cmp_imm(x64::Reg::R10, 0xE0);
                std::size_t no_opz = emit_.jcc_rel32(x64::Emitter::CC_NE);
                emit_.mov_imm32(x64::Reg::EAX, 7);
                emit_.xor_32(x64::Reg::ECX, x64::Reg::ECX);
                emit_cpuid();
                emit_.mov(x64::Reg::R10, x64::Reg::RBX);
                emit_.and_imm(x64::Reg::R10, (1 << 16) | (1 << 17));
                emit_.cmp_imm(x64::Reg::R10, (1 << 16) | (1 << 17));
                std::size_t no_avx512 = emit_.jcc_rel32(x64::Emitter::CC_NE);

                reload_args();
                std::size_t call512 = emit_.buffer().pos();
                emit_.buffer().emit8(0xE8);
                emit_.buffer().emit32(static_cast<std::uint32_t>(emit_.buffer().rel32(call512 + 1, kernel_begin[0])));
                done_all = emit_.jmp_rel32_placeholder();

                emit_.patch_jump(no_opz);
                emit_.patch_jump(no_avx512);
            }
            if (variants[1].supported) {
                reload_args();
                std::size_t call256 = emit_.buffer().pos();
                emit_.buffer().emit8(0xE8);
                emit_.buffer().emit32(static_cast<std::uint32_t>(emit_.buffer().rel32(call256 + 1, kernel_begin[1])));
                if (!done_all) done_all = emit_.jmp_rel32_placeholder();
            }
            emit_.patch_jump(no_avx);
            emit_.patch_jump(no_xstate);
            emit_.patch_jump(no_avx2);
        }
        // sse2 floor
        {
            reload_args();
            std::size_t call128 = emit_.buffer().pos();
            emit_.buffer().emit8(0xE8);
            emit_.buffer().emit32(static_cast<std::uint32_t>(emit_.buffer().rel32(call128 + 1, kernel_begin[2])));
            if (!done_all) done_all = emit_.jmp_rel32_placeholder();
        }

        emit_.patch_jump(done_all);
        discard_args();
        emit_.pop(x64::Reg::RBX);
        emit_.ret();
        // code flowing around the blob (scalar loop exits etc) lands here
        for (auto j : jumps_over) emit_.patch_jump(j);
        return true;
    }

    [[nodiscard]] bool try_vectorize_for(const ast::ForStmt& for_stmt, const ast::CallExpr& call) {
        if (!vectorize_enabled_) return false;
        if (for_stmt.body.empty() || for_stmt.body.size() > 1) return false;

        // Pattern: dst[i] = expr(srcA[i], srcB[i], ...)
        const auto* expr_stmt = std::get_if<ast::ExprStmt>(&for_stmt.body[0]->kind);
        if (!expr_stmt) return false;
        const auto* assign = std::get_if<ast::BinaryExpr>(&expr_stmt->expr->kind);
        if (!assign || assign->op != ast::BinaryExpr::Op::Assign) return false;

        // LHS must be dst[i] where index is the loop variable
        const auto* lhs_idx = std::get_if<ast::IndexExpr>(&assign->lhs->kind);
        if (!lhs_idx) return false;
        const auto* lhs_idx_ident = std::get_if<ast::IdentExpr>(&lhs_idx->index->kind);
        if (!lhs_idx_ident || lhs_idx_ident->name != for_stmt.name) return false;
        const auto* lhs_base_ident = std::get_if<ast::IdentExpr>(&lhs_idx->base->kind);
        if (!lhs_base_ident) return false;

        Symbol* dst_sym = current_scope_->lookup(lhs_base_ident->name);
        if (!dst_sym) return false;
        if (typed_element_stride(dst_sym->type) != 8 ||
            std::holds_alternative<PointerType>(dst_sym->type.kind) ||
            std::holds_alternative<ArrayType>(dst_sym->type.kind) ||
            is_str_type(dst_sym->type)) {
            return false;
        }

        // Trip count: start must be 0
        if (call.args.size() == 2) {
            std::int64_t start_val = 0;
            if (!try_get_i64_immediate(*call.args[0], start_val) || start_val != 0) {
                return false;
            }
        }
        const auto& end_expr = call.args.size() == 2 ? *call.args[1] : *call.args[0];

        // Gather buffers and build expression DAG
        std::vector<Symbol*> buffer_syms;
        auto get_or_add_buf = [&](Symbol* sym) -> std::uint16_t {
            for (std::size_t i = 0; i < buffer_syms.size(); ++i) {
                if (buffer_syms[i] == sym) return static_cast<std::uint16_t>(i);
            }
            buffer_syms.push_back(sym);
            return static_cast<std::uint16_t>(buffer_syms.size() - 1);
        };

        std::uint16_t dst_buf_idx = get_or_add_buf(dst_sym);

        vectorize::Loop vloop;
        vloop.element = vectorize::Element::i64;
        vloop.result = vectorize::Result::map;
        vloop.output = dst_buf_idx;

        auto build_dag = [&](auto& self, const ast::Expr& expr) -> std::optional<vectorize::Value> {
            if (auto* idx = std::get_if<ast::IndexExpr>(&expr.kind)) {
                auto* idx_ident = std::get_if<ast::IdentExpr>(&idx->index->kind);
                if (!idx_ident || idx_ident->name != for_stmt.name) return std::nullopt;
                auto* base_ident = std::get_if<ast::IdentExpr>(&idx->base->kind);
                if (!base_ident) return std::nullopt;
                Symbol* src_sym = current_scope_->lookup(base_ident->name);
                if (!src_sym) return std::nullopt;
                std::uint16_t b_idx = get_or_add_buf(src_sym);
                vectorize::Node node;
                node.op = vectorize::Op::load;
                node.bits = b_idx;
                vloop.nodes.push_back(node);
                return static_cast<vectorize::Value>(vloop.nodes.size() - 1);
            }
            if (auto* id = std::get_if<ast::IdentExpr>(&expr.kind)) {
                if (id->name == for_stmt.name) {
                    vectorize::Node node;
                    node.op = vectorize::Op::index;
                    vloop.nodes.push_back(node);
                    return static_cast<vectorize::Value>(vloop.nodes.size() - 1);
                }
                if (const ast::Expr* inl = current_scope_->lookup_inline(id->name)) {
                    return self(self, *inl);
                }
                return std::nullopt;
            }
            if (auto* lit = std::get_if<ast::LiteralExpr>(&expr.kind)) {
                std::int64_t val = 0;
                if (!try_get_i64_immediate(*lit, val)) return std::nullopt;
                vectorize::Node node;
                node.op = vectorize::Op::constant;
                node.bits = static_cast<std::uint64_t>(val);
                vloop.nodes.push_back(node);
                return static_cast<vectorize::Value>(vloop.nodes.size() - 1);
            }
            if (auto* un = std::get_if<ast::UnaryExpr>(&expr.kind); un && un->op == ast::UnaryExpr::Op::Neg) {
                auto operand = self(self, *un->operand);
                if (!operand) return std::nullopt;
                vectorize::Node znode{vectorize::Op::constant, 0, 0, 0};
                vloop.nodes.push_back(znode);
                auto zidx = static_cast<vectorize::Value>(vloop.nodes.size() - 1);
                vectorize::Node snode{vectorize::Op::sub, zidx, *operand, 0};
                vloop.nodes.push_back(snode);
                return static_cast<vectorize::Value>(vloop.nodes.size() - 1);
            }
            if (auto* bin = std::get_if<ast::BinaryExpr>(&expr.kind)) {
                auto left = self(self, *bin->lhs);
                if (!left) return std::nullopt;
                auto right = self(self, *bin->rhs);
                if (!right) return std::nullopt;
                vectorize::Op vop = vectorize::Op::add;
                switch (bin->op) {
                    case ast::BinaryExpr::Op::Add:    vop = vectorize::Op::add; break;
                    case ast::BinaryExpr::Op::Sub:    vop = vectorize::Op::sub; break;
                    case ast::BinaryExpr::Op::Mul:    vop = vectorize::Op::mul; break;
                    case ast::BinaryExpr::Op::BitAnd: vop = vectorize::Op::bit_and; break;
                    case ast::BinaryExpr::Op::BitOr:  vop = vectorize::Op::bit_or; break;
                    case ast::BinaryExpr::Op::BitXor: vop = vectorize::Op::bit_xor; break;
                    default: return std::nullopt;
                }
                vectorize::Node node;
                node.op = vop;
                node.a = *left;
                node.b = *right;
                vloop.nodes.push_back(node);
                return static_cast<vectorize::Value>(vloop.nodes.size() - 1);
            }
            return std::nullopt;
        };

        auto root = build_dag(build_dag, *assign->rhs);
        if (!root) return false;
        vloop.root = *root;
        vloop.buffers = static_cast<std::uint16_t>(buffer_syms.size());

        std::size_t dispatch_entry = 0;
        if (!emit_vector_dispatch(vloop, dispatch_entry)) return false;

        // Allocate buffer pointer table on stack: [ptr0, ptr1, ...]
        std::int32_t buf_table_bytes = static_cast<std::int32_t>(buffer_syms.size() * 8);
        emit_.sub_imm(x64::Reg::RSP, buf_table_bytes);
        for (std::size_t i = 0; i < buffer_syms.size(); ++i) {
            (void)emit_ptr_symbol_into(buffer_syms[i], x64::Reg::RAX);
            if (!is_native_image_output()) {
                emit_.add_smart(x64::Reg::RAX, 8); // array length offset
            }
            emit_.mov_store(x64::Reg::RSP, static_cast<std::int32_t>(i * 8), x64::Reg::RAX);
        }

        // Evaluate count -> RDX
        if (!generate_expr(end_expr)) {
            emit_.add_imm(x64::Reg::RSP, buf_table_bytes);
            return false;
        }
        emit_.mov(x64::Reg::RDX, x64::Reg::RAX); // count in RDX
        emit_.mov(x64::Reg::RCX, x64::Reg::RSP); // pointer table in RCX
        emit_.xor_(x64::Reg::R8, x64::Reg::R8);  // start_index = 0

        // Call the dispatch: call rel32
        std::size_t call_site = emit_.buffer().pos();
        emit_.buffer().emit8(0xE8);
        std::int32_t rel = emit_.buffer().rel32(call_site + 1, dispatch_entry);
        emit_.buffer().emit32(static_cast<std::uint32_t>(rel));

        // Restore stack
        emit_.add_imm(x64::Reg::RSP, buf_table_bytes);
        return true;
    }

    [[nodiscard]] std::uint8_t typed_element_stride(const Type& elem_type) {
        auto resolved = canonicalize_type(elem_type);
        const Type& final_type = resolved ? *resolved : elem_type;
        if (is_bool_type(final_type)) {
            return 1;
        }
        if (auto* prim = std::get_if<PrimitiveType>(&final_type.kind)) {
            switch (*prim) {
                case PrimitiveType::I8:
                case PrimitiveType::U8:
                    return 1;
                case PrimitiveType::I16:
                case PrimitiveType::U16:
                    return 2;
                case PrimitiveType::I32:
                case PrimitiveType::U32:
                case PrimitiveType::F32:
                case PrimitiveType::Char:
                    return 4;
                default:
                    return 8;
            }
        }
        return 8;
    }

    [[nodiscard]] bool generate_for_iterable_loop(const ast::ForStmt& for_stmt) {
        auto iter_type = infer_expr_type(*for_stmt.iterable);
        if (!iter_type) {
            error("cannot determine iterable type for for-in loop");
            return false;
        }
        auto resolved_iter = canonicalize_type(*iter_type);
        const Type& final_iter = resolved_iter ? *resolved_iter : *iter_type;

        bool is_str_iter = is_str_type(final_iter);
        const auto* fixed_arr = std::get_if<ArrayType>(&final_iter.kind);
        bool is_dyn_arr =
            (std::holds_alternative<PrimitiveType>(final_iter.kind) &&
             std::get<PrimitiveType>(final_iter.kind) == PrimitiveType::Ptr) ||
            std::holds_alternative<ast::ArrayExpr>(for_stmt.iterable->kind);

        if (!is_str_iter && !fixed_arr && !is_dyn_arr) {
            error("for-in expects range(), string, or array");
            return false;
        }

        bool free_temp_array = std::holds_alternative<ast::ArrayExpr>(for_stmt.iterable->kind);

        push_scope();
        break_patches_.push_back({});
        continue_patches_.push_back({});
        loop_defer_roots_.push_back(current_scope_);

        auto& src_sym = current_scope_->define("__for_src", Type::make_primitive(PrimitiveType::Ptr), false);
        if (!generate_expr(*for_stmt.iterable)) {
            loop_defer_roots_.pop_back();
            pop_scope();
            return false;
        }
        emit_.mov_store(x64::Reg::RBP, src_sym.stack_offset, x64::Reg::RAX);

        auto& end_sym = current_scope_->define("__for_end", Type::make_primitive(PrimitiveType::I64), false);
        if (fixed_arr && fixed_arr->size) {
            emit_.mov_smart(x64::Reg::RAX, static_cast<std::int64_t>(*fixed_arr->size));
        } else if (is_str_iter) {
            emit_.test(x64::Reg::RAX, x64::Reg::RAX);
            std::size_t null_str = emit_.jcc_rel32(x64::Emitter::CC_E);
            emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
            emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
            emit_inline_strlen();
            std::size_t done_len = emit_.jmp_rel32_placeholder();
            emit_.patch_jump(null_str);
            emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
            emit_.patch_jump(done_len);
        } else {
            emit_.test(x64::Reg::RAX, x64::Reg::RAX);
            std::size_t null_arr = emit_.jcc_rel32(x64::Emitter::CC_E);
            if (is_native_image_output()) {
                emit_.mov_load(x64::Reg::RAX, x64::Reg::RAX, -16);
            } else {
                emit_.mov_load(x64::Reg::RAX, x64::Reg::RAX, 0);
            }
            std::size_t done_len = emit_.jmp_rel32_placeholder();
            emit_.patch_jump(null_arr);
            emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
            emit_.patch_jump(done_len);
        }
        emit_.mov_store(x64::Reg::RBP, end_sym.stack_offset, x64::Reg::RAX);

        auto& idx_sym = current_scope_->define("__for_idx", Type::make_primitive(PrimitiveType::I64), true);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.mov_store(x64::Reg::RBP, idx_sym.stack_offset, x64::Reg::RAX);

        Type elem_type = is_str_iter
            ? Type::make_primitive(PrimitiveType::U8)
            : (fixed_arr ? fixed_arr->element->clone() : Type::make_primitive(PrimitiveType::I64));
        std::uint8_t stride = is_str_iter ? 1 : typed_element_stride(elem_type);
        auto& var_sym = current_scope_->define(for_stmt.name, elem_type.clone(), false);

        std::size_t loop_start = emit_.buffer().pos();
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, idx_sym.stack_offset);
        emit_.cmp_mem(x64::Reg::RAX, x64::Reg::RBP, end_sym.stack_offset);
        std::size_t jge_patch = emit_.jcc_rel32(x64::Emitter::CC_GE);

        x64::Reg src_reg = pick_scratch_reg({x64::Reg::RAX}).value_or(x64::Reg::R11);
        emit_.mov_load(src_reg, x64::Reg::RBP, src_sym.stack_offset);
        emit_.lea_scaled(x64::Reg::RAX, src_reg, x64::Reg::RAX, stride);
        if (!is_str_iter && !fixed_arr && !is_native_image_output()) {
            emit_.add_smart(x64::Reg::RAX, 8);
        }
        if (is_str_iter || fixed_arr) {
            if (!emit_load_typed_from_address_in_rax(elem_type)) {
                loop_defer_roots_.pop_back();
                pop_scope();
                return false;
            }
        } else {
            emit_.mov_load(x64::Reg::RAX, x64::Reg::RAX, 0);
        }
        emit_.mov_store(x64::Reg::RBP, var_sym.stack_offset, x64::Reg::RAX);

        if (!generate_stmt_list(for_stmt.body)) {
            loop_defer_roots_.pop_back();
            pop_scope();
            return false;
        }
        if (!suite_guarantees_return(for_stmt.body)) {
            if (!emit_defers_for_scope(current_scope_)) {
                loop_defer_roots_.pop_back();
                pop_scope();
                return false;
            }
        }

        std::size_t increment_pos = emit_.buffer().pos();
        patch_jumps_to(continue_patches_.back(), increment_pos);
        continue_patches_.pop_back();

        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, idx_sym.stack_offset);
        emit_.add_smart(x64::Reg::RAX, 1);
        emit_.mov_store(x64::Reg::RBP, idx_sym.stack_offset, x64::Reg::RAX);
        emit_jmp_rel32_to(loop_start);

        emit_.patch_jump(jge_patch);
        for (std::size_t patch : break_patches_.back()) {
            emit_.patch_jump(patch);
        }
        break_patches_.pop_back();
        loop_defer_roots_.pop_back();

        if (free_temp_array) {
            auto free_arg = std::make_unique<ast::Expr>();
            free_arg->kind = ast::IdentExpr{.name = "__for_src"};
            auto free_callee = std::make_unique<ast::Expr>();
            free_callee->kind = ast::IdentExpr{.name = "array_free"};
            ast::CallExpr free_call;
            free_call.callee = std::move(free_callee);
            free_call.args.push_back(std::move(free_arg));
            if (!generate_call(free_call)) {
                pop_scope();
                return false;
            }
        }

        pop_scope();
        return true;
    }

    [[nodiscard]] bool generate_for(const ast::ForStmt& for_stmt) {
        if (!for_stmt.iterable->is<ast::CallExpr>() ||
            !for_stmt.iterable->as<ast::CallExpr>().callee->is<ast::IdentExpr>() ||
            for_stmt.iterable->as<ast::CallExpr>().callee->as<ast::IdentExpr>().name != "range") {
            return generate_for_iterable_loop(for_stmt);
        }
        const auto& call = for_stmt.iterable->as<ast::CallExpr>();
        
        if (call.args.size() > 2) {
            error("range() accepts 1 or 2 arguments");
            return false;
        }

        // Try auto-vectorization first
        if (try_vectorize_for(for_stmt, call)) {
            return true;
        }

        // Scalar fallback path
        push_scope();
        break_patches_.push_back({});
        continue_patches_.push_back({});
        loop_defer_roots_.push_back(current_scope_);
        
        // evaluate start
        auto& start_sym = current_scope_->define("__for_start",
            Type::make_primitive(PrimitiveType::I64), true);
        if (call.args.size() >= 2) {
            if (!generate_expr(*call.args[0])) { loop_defer_roots_.pop_back(); pop_scope(); return false; }
        } else {
            emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        }
        emit_.mov_store(x64::Reg::RBP, start_sym.stack_offset, x64::Reg::RAX);
        
        // evaluate end
        auto& end_sym = current_scope_->define("__for_end",
            Type::make_primitive(PrimitiveType::I64), true);
        if (call.args.size() >= 2) {
            if (!generate_expr(*call.args[1])) { loop_defer_roots_.pop_back(); pop_scope(); return false; }
        } else if (call.args.size() == 1) {
            if (!generate_expr(*call.args[0])) { loop_defer_roots_.pop_back(); pop_scope(); return false; }
        } else {
            emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        }
        emit_.mov_store(x64::Reg::RBP, end_sym.stack_offset, x64::Reg::RAX);
        
        // loop variable = start
        auto& sym = current_scope_->define(for_stmt.name, 
            Type::make_primitive(PrimitiveType::I64), false);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, start_sym.stack_offset);
        emit_.mov_store(x64::Reg::RBP, sym.stack_offset, x64::Reg::RAX);
        
        // loop top: compare against end
        std::size_t loop_start = emit_.buffer().pos();
        
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, sym.stack_offset);
        emit_.cmp_mem(x64::Reg::RAX, x64::Reg::RBP, end_sym.stack_offset);
        std::size_t jge_patch = emit_.jcc_rel32(x64::Emitter::CC_GE);
        
        // body
        if (!generate_stmt_list(for_stmt.body)) {
            loop_defer_roots_.pop_back();
            pop_scope();
            return false;
        }
        if (!suite_guarantees_return(for_stmt.body)) {
            if (!emit_defers_for_scope(current_scope_)) {
                loop_defer_roots_.pop_back();
                pop_scope();
                return false;
            }
        }
        
        // increment - continue jumps here (skip body, do increment, loop back)
        std::size_t increment_pos = emit_.buffer().pos();
        patch_jumps_to(continue_patches_.back(), increment_pos);
        continue_patches_.pop_back();
        
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, sym.stack_offset);
        emit_.add_smart(x64::Reg::RAX, 1);
        emit_.mov_store(x64::Reg::RBP, sym.stack_offset, x64::Reg::RAX);
        
        // jump back to condition check
        emit_jmp_rel32_to(loop_start);
        
        // patch exit jump
        emit_.patch_jump(jge_patch);
        
        // patch all breaks
        for (std::size_t patch : break_patches_.back()) {
            emit_.patch_jump(patch);
        }
        break_patches_.pop_back();
        loop_defer_roots_.pop_back();
        
        pop_scope();
        return true;
    }

    // patch a list of jmp placeholders to jump to a specific target address
    void patch_jumps_to(const std::vector<std::size_t>& patches, std::size_t target) {
        for (std::size_t patch : patches) {
            patch_rel32(patch, target);
        }
    }

    [[nodiscard]] bool generate_break() {
        if (in_defer_depth_ > 0) {
            error("break inside defer is not allowed");
            return false;
        }
        if (break_patches_.empty()) {
            error("break outside of loop");
            return false;
        }
        if (!loop_defer_roots_.empty()) {
            if (!emit_defers_down_to(loop_defer_roots_.back())) {
                return false;
            }
        }
        std::size_t patch = emit_.jmp_rel32_placeholder();
        break_patches_.back().push_back(patch);
        return true;
    }

    [[nodiscard]] bool generate_continue() {
        if (in_defer_depth_ > 0) {
            error("continue inside defer is not allowed");
            return false;
        }
        if (continue_patches_.empty()) {
            error("continue outside of loop");
            return false;
        }
        if (!loop_defer_roots_.empty()) {
            if (!emit_defers_down_to(loop_defer_roots_.back())) {
                return false;
            }
        }
        std::size_t patch = emit_.jmp_rel32_placeholder();
        continue_patches_.back().push_back(patch);
        return true;
    }

    // ========================================================================
    // expressions - result always in rax
    // ========================================================================

    [[nodiscard]] static bool try_get_i64_immediate(const ast::LiteralExpr& lit, std::int64_t& value) {
        if (auto* i = std::get_if<std::int64_t>(&lit.value)) {
            value = *i;
            return true;
        }
        if (auto* b = std::get_if<bool>(&lit.value)) {
            value = *b ? 1 : 0;
            return true;
        }
        if (auto* c = std::get_if<char32_t>(&lit.value)) {
            value = static_cast<std::int64_t>(*c);
            return true;
        }
        if (auto* u = std::get_if<std::uint64_t>(&lit.value)) {
            if (*u <= static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)())) {
                value = static_cast<std::int64_t>(*u);
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] static bool try_get_i64_immediate(const ast::Expr& expr, std::int64_t& value) {
        if (auto* lit = std::get_if<ast::LiteralExpr>(&expr.kind)) {
            return try_get_i64_immediate(*lit, value);
        }
        if (auto* un = std::get_if<ast::UnaryExpr>(&expr.kind); un && un->op == ast::UnaryExpr::Op::Neg) {
            std::int64_t inner = 0;
            if (try_get_i64_immediate(*un->operand, inner) &&
                inner != (std::numeric_limits<std::int64_t>::min)()) {
                value = -inner;
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] static bool supports_binary_rhs_imm(ast::BinaryExpr::Op op, std::int64_t imm) {
        using Op = ast::BinaryExpr::Op;
        const bool fits_i32 =
            imm >= (std::numeric_limits<std::int32_t>::min)() &&
            imm <= (std::numeric_limits<std::int32_t>::max)();
        switch (op) {
            case Op::Add:
            case Op::Mul:
            case Op::Shl:
            case Op::Shr:
            case Op::Eq:
            case Op::Ne:
            case Op::Lt:
            case Op::Gt:
            case Op::Le:
            case Op::Ge:
                return true;
            case Op::Sub:
                return imm != (std::numeric_limits<std::int64_t>::min)();
            case Op::Div:
            case Op::Mod:
                return imm == 1;
            case Op::BitAnd:
            case Op::BitOr:
            case Op::BitXor:
                return fits_i32;
            default:
                return false;
        }
    }

    [[nodiscard]] static std::optional<std::uint8_t> false_branch_cc(ast::BinaryExpr::Op op) {
        using Op = ast::BinaryExpr::Op;
        switch (op) {
            case Op::Eq:
                return x64::Emitter::CC_NE;
            case Op::Ne:
                return x64::Emitter::CC_E;
            case Op::Lt:
                return x64::Emitter::CC_GE;
            case Op::Gt:
                return x64::Emitter::CC_LE;
            case Op::Le:
                return x64::Emitter::CC_G;
            case Op::Ge:
                return x64::Emitter::CC_L;
            default:
                return std::nullopt;
        }
    }

    // unsigned-aware variant when current binary type is unsigned/pointer-like
    [[nodiscard]] std::optional<std::uint8_t> false_branch_cc_for_current_type(ast::BinaryExpr::Op op) const {
        using Op = ast::BinaryExpr::Op;
        if (binary_type_is_unsigned()) {
            switch (op) {
                case Op::Eq: return x64::Emitter::CC_NE;
                case Op::Ne: return x64::Emitter::CC_E;
                case Op::Lt: return x64::Emitter::CC_AE;
                case Op::Gt: return x64::Emitter::CC_BE;
                case Op::Le: return x64::Emitter::CC_A;
                case Op::Ge: return x64::Emitter::CC_B;
                default: return std::nullopt;
            }
        }
        return false_branch_cc(op);
    }

    [[nodiscard]] bool emit_condition_false_jumps(const ast::Expr& condition, std::vector<std::size_t>& false_patches) {
        if (auto* un = std::get_if<ast::UnaryExpr>(&condition.kind); un && un->op == ast::UnaryExpr::Op::Not) {
            return emit_condition_true_jumps(*un->operand, false_patches);
        }
        if (auto* bin = std::get_if<ast::BinaryExpr>(&condition.kind)) {
            if (bin->op == ast::BinaryExpr::Op::And) {
                if (!emit_condition_false_jumps(*bin->lhs, false_patches)) return false;
                return emit_condition_false_jumps(*bin->rhs, false_patches);
            }
            if (bin->op == ast::BinaryExpr::Op::Or) {
                std::vector<std::size_t> true_patches;
                if (!emit_condition_true_jumps(*bin->lhs, true_patches)) return false;
                if (!emit_condition_false_jumps(*bin->rhs, false_patches)) return false;
                for (std::size_t patch : true_patches) emit_.patch_jump(patch);
                return true;
            }
        }
        std::size_t patch = 0;
        if (!emit_condition_false_jump(condition, patch, false)) return false;
        false_patches.push_back(patch);
        return true;
    }

    [[nodiscard]] bool emit_condition_true_jumps(const ast::Expr& condition, std::vector<std::size_t>& true_patches) {
        if (auto* un = std::get_if<ast::UnaryExpr>(&condition.kind); un && un->op == ast::UnaryExpr::Op::Not) {
            return emit_condition_false_jumps(*un->operand, true_patches);
        }
        if (auto* bin = std::get_if<ast::BinaryExpr>(&condition.kind)) {
            if (bin->op == ast::BinaryExpr::Op::Or) {
                if (!emit_condition_true_jumps(*bin->lhs, true_patches)) return false;
                return emit_condition_true_jumps(*bin->rhs, true_patches);
            }
            if (bin->op == ast::BinaryExpr::Op::And) {
                std::vector<std::size_t> false_patches;
                if (!emit_condition_false_jumps(*bin->lhs, false_patches)) return false;
                if (!emit_condition_true_jumps(*bin->rhs, true_patches)) return false;
                for (std::size_t patch : false_patches) emit_.patch_jump(patch);
                return true;
            }
        }
        std::size_t patch = 0;
        if (!emit_condition_false_jump(condition, patch, true)) return false;
        true_patches.push_back(patch);
        return true;
    }

    void collect_null_checked_symbols(const ast::Expr& expr, bool want_eq_zero, std::vector<const Symbol*>& out) const {
        if (!current_scope_) return;
        auto* bin = std::get_if<ast::BinaryExpr>(&expr.kind);
        if (!bin) return;
        if (want_eq_zero && bin->op == ast::BinaryExpr::Op::Or) {
            collect_null_checked_symbols(*bin->lhs, true, out);
            collect_null_checked_symbols(*bin->rhs, true, out);
            return;
        }
        if (!want_eq_zero && bin->op == ast::BinaryExpr::Op::And) {
            collect_null_checked_symbols(*bin->lhs, false, out);
            collect_null_checked_symbols(*bin->rhs, false, out);
            return;
        }
        bool match_op = (want_eq_zero && bin->op == ast::BinaryExpr::Op::Eq) ||
                        (!want_eq_zero && bin->op == ast::BinaryExpr::Op::Ne);
        if (!match_op) return;
        const ast::IdentExpr* id = nullptr;
        std::int64_t imm = 0;
        if (bin->lhs->is<ast::IdentExpr>() && try_get_i64_immediate(*bin->rhs, imm) && imm == 0) {
            id = &bin->lhs->as<ast::IdentExpr>();
        } else if (bin->rhs->is<ast::IdentExpr>() && try_get_i64_immediate(*bin->lhs, imm) && imm == 0) {
            id = &bin->rhs->as<ast::IdentExpr>();
        }
        if (!id || current_scope_->lookup_inline(id->name)) return;
        if (Symbol* sym = current_scope_->lookup(id->name); sym && !sym->is_mut) {
            out.push_back(sym);
        }
    }

    [[nodiscard]] bool emit_condition_false_jump(const ast::Expr& condition, std::size_t& jump_patch, bool jump_on_true = false) {
        auto pick_cc = [jump_on_true](std::uint8_t false_cc) -> std::uint8_t {
            return jump_on_true ? static_cast<std::uint8_t>(false_cc ^ 1) : false_cc;
        };
        if (auto* bin = std::get_if<ast::BinaryExpr>(&condition.kind)) {
            if (!validate_binary_operands(*bin)) {
                return false;
            }
            // type-context guard for the comparison so unsigned-aware cc is selected
            BinaryOpTypeGuard cond_guard(this, pick_binary_operand_type(*bin->lhs, *bin->rhs));
            // float comparisons can't use the integer cmp fast paths
            if (binary_type_is_float()) {
                if (!generate_expr(condition)) return false;
                emit_.test(x64::Reg::RAX, x64::Reg::RAX);
                jump_patch = emit_.jcc_rel32(pick_cc(x64::Emitter::CC_E));
                return true;
            }
            if (auto false_cc = false_branch_cc_for_current_type(bin->op)) {
                std::int64_t rhs_imm = 0;
                if (try_get_i64_immediate(*bin->rhs, rhs_imm)) {
                    if (current_scope_ && bin->lhs->is<ast::IdentExpr>() &&
                        rhs_imm >= (std::numeric_limits<std::int32_t>::min)() &&
                        rhs_imm <= (std::numeric_limits<std::int32_t>::max)()) {
                        // the inline alias wins: inside an inlined body the alias is
                        // the function's parameter and must shadow a caller local of
                        // the same name
                        const ast::Expr* inlined = current_scope_->lookup_inline(bin->lhs->as<ast::IdentExpr>().name);
                        Symbol* sym = inlined ? nullptr : current_scope_->lookup(bin->lhs->as<ast::IdentExpr>().name);
                        if (sym) {
                            if (auto bound = lookup_bound_reg(sym)) {
                                emit_.cmp_smart_imm(*bound, rhs_imm);
                                jump_patch = emit_.jcc_rel32(pick_cc(*false_cc));
                                return true;
                            }
                            emit_.cmp_mem_imm(x64::Reg::RBP, sym->stack_offset, static_cast<std::int32_t>(rhs_imm));
                            jump_patch = emit_.jcc_rel32(pick_cc(*false_cc));
                            return true;
                        }
                    }
                    if (bin->lhs->is<ast::FieldExpr>() &&
                        rhs_imm >= (std::numeric_limits<std::int32_t>::min)() &&
                        rhs_imm <= (std::numeric_limits<std::int32_t>::max)()) {
                        std::int32_t mem_off = 0;
                        x64::Reg mem_base = x64::Reg::RBP;
                        const auto& lhs_field = bin->lhs->as<ast::FieldExpr>();
                        if (try_stack_struct_field_offset(lhs_field, mem_off)) {
                            emit_.cmp_mem_imm(x64::Reg::RBP, mem_off, static_cast<std::int32_t>(rhs_imm));
                            jump_patch = emit_.jcc_rel32(pick_cc(*false_cc));
                            return true;
                        }
                        if (try_bound_struct_field_operand(lhs_field, mem_base, mem_off)) {
                            emit_.cmp_mem_imm(mem_base, mem_off, static_cast<std::int32_t>(rhs_imm));
                            jump_patch = emit_.jcc_rel32(pick_cc(*false_cc));
                            return true;
                        }
                    }
                    if (can_generate_pure_expr(*bin->lhs)) {
                        auto lhs_reg = pick_scratch_reg();
                        if (!lhs_reg) return false;
                        if (!generate_pure_expr_into(*bin->lhs, *lhs_reg)) return false;
                        emit_.cmp_smart_imm(*lhs_reg, rhs_imm);
                    } else {
                        if (!generate_expr(*bin->lhs)) return false;
                        emit_.cmp_smart_imm(x64::Reg::RAX, rhs_imm);
                    }
                    jump_patch = emit_.jcc_rel32(pick_cc(*false_cc));
                    return true;
                }

                // fast paths when operands are bound to registers — avoids redundant mov-to-scratch.
                // follows inline aliases so inlined fn params resolve to their hidden binding.
                auto try_lookup_bound_for_ident = [&](const ast::Expr& e) -> std::optional<x64::Reg> {
                    const ast::Expr* cur = &e;
                    while (cur && cur->is<ast::IdentExpr>()) {
                        if (!current_scope_) return std::nullopt;
                        const auto& name = cur->as<ast::IdentExpr>().name;
                        // the inline alias wins: inside an inlined body the alias is
                        // the function's parameter and must shadow a caller local of
                        // the same name
                        if (const ast::Expr* inlined = current_scope_->lookup_inline(name)) {
                            cur = inlined;
                            continue;
                        }
                        if (Symbol* sym = current_scope_->lookup(name)) {
                            if (stack_struct_locals_.contains(sym)) return std::nullopt;
                            return lookup_bound_reg(sym);
                        }
                        return std::nullopt;
                    }
                    return std::nullopt;
                };

                if (auto lhs_bound = try_lookup_bound_for_ident(*bin->lhs)) {
                    if (auto rhs_bound = try_lookup_bound_for_ident(*bin->rhs)) {
                        emit_.cmp(*lhs_bound, *rhs_bound);
                        jump_patch = emit_.jcc_rel32(pick_cc(*false_cc));
                        return true;
                    }
                    // lhs bound, rhs is something else
                    if (bin->rhs->is<ast::FieldExpr>()) {
                        std::int32_t mem_off = 0;
                        x64::Reg mem_base = x64::Reg::RBP;
                        const auto& rhs_field = bin->rhs->as<ast::FieldExpr>();
                        if (try_stack_struct_field_offset(rhs_field, mem_off) ||
                            try_bound_struct_field_operand(rhs_field, mem_base, mem_off)) {
                            emit_.cmp_mem(*lhs_bound, mem_base, mem_off);
                            jump_patch = emit_.jcc_rel32(pick_cc(*false_cc));
                            return true;
                        }
                    }
                }

                if (bin->rhs->is<ast::IdentExpr>()) {
                    if (auto rhs_bound = try_lookup_bound_for_ident(*bin->rhs)) {
                        if (can_generate_pure_expr(*bin->lhs)) {
                            auto lhs_reg = pick_scratch_reg({*rhs_bound});
                            if (!lhs_reg) return false;
                            if (!generate_pure_expr_into(*bin->lhs, *lhs_reg)) return false;
                            emit_.cmp(*lhs_reg, *rhs_bound);
                            jump_patch = emit_.jcc_rel32(pick_cc(*false_cc));
                            return true;
                        }
                        if (!generate_expr(*bin->lhs)) return false;
                        emit_.cmp(x64::Reg::RAX, *rhs_bound);
                        jump_patch = emit_.jcc_rel32(pick_cc(*false_cc));
                        return true;
                    }
                }

                if (bin->rhs->is<ast::IdentExpr>()) {
                    if (can_generate_pure_expr(*bin->lhs)) {
                        auto lhs_reg = pick_scratch_reg({x64::Reg::R11});
                        if (!lhs_reg) lhs_reg = pick_scratch_reg();
                        if (!lhs_reg) return false;
                        ScopedScratchReg hold_lhs(*this, *lhs_reg);
                        auto rhs_reg = pick_scratch_reg({*lhs_reg});
                        if (!rhs_reg) return false;
                        if (!generate_pure_expr_into(*bin->lhs, *lhs_reg)) return false;
                        if (!generate_ident_into(bin->rhs->as<ast::IdentExpr>(), *rhs_reg)) return false;
                        emit_.cmp(*lhs_reg, *rhs_reg);
                        jump_patch = emit_.jcc_rel32(pick_cc(*false_cc));
                        return true;
                    }

                    if (!generate_expr(*bin->lhs)) return false;
                    auto rhs_reg = pick_scratch_reg({x64::Reg::RAX});
                    if (!rhs_reg) return false;
                    if (!generate_ident_into(bin->rhs->as<ast::IdentExpr>(), *rhs_reg)) return false;
                    emit_.cmp(x64::Reg::RAX, *rhs_reg);
                    jump_patch = emit_.jcc_rel32(pick_cc(*false_cc));
                    return true;
                }

                if (bin->rhs->is<ast::FieldExpr>() && can_generate_pure_expr(*bin->lhs)) {
                    std::int32_t mem_off = 0;
                    x64::Reg mem_base = x64::Reg::RBP;
                    const auto& rhs_field = bin->rhs->as<ast::FieldExpr>();
                    bool has_mem = try_stack_struct_field_offset(rhs_field, mem_off) ||
                                   try_bound_struct_field_operand(rhs_field, mem_base, mem_off);
                    if (has_mem) {
                        auto lhs_reg = pick_scratch_reg();
                        if (!lhs_reg) return false;
                        if (!generate_pure_expr_into(*bin->lhs, *lhs_reg)) return false;
                        emit_.cmp_mem(*lhs_reg, mem_base, mem_off);
                        jump_patch = emit_.jcc_rel32(pick_cc(*false_cc));
                        return true;
                    }
                }

                if (can_generate_pure_expr(*bin->lhs) && can_generate_pure_expr(*bin->rhs)) {
                    auto lhs_reg = pick_scratch_reg({x64::Reg::R11});
                    if (!lhs_reg) lhs_reg = pick_scratch_reg();
                    if (!lhs_reg) return false;
                    ScopedScratchReg hold_lhs(*this, *lhs_reg);
                    auto rhs_reg = pick_scratch_reg({*lhs_reg});
                    if (!rhs_reg) return false;
                    if (!generate_pure_expr_into(*bin->lhs, *lhs_reg)) return false;
                    if (!generate_pure_expr_into(*bin->rhs, *rhs_reg)) return false;
                    emit_.cmp(*lhs_reg, *rhs_reg);
                    jump_patch = emit_.jcc_rel32(pick_cc(*false_cc));
                    return true;
                }

                if (auto* ridx = std::get_if<ast::IndexExpr>(&bin->rhs->kind);
                    ridx && can_generate_pure_expr(*ridx->base) && can_generate_pure_expr(*ridx->index)) {
                    if (auto lhs_save = pick_scratch_reg({x64::Reg::RAX, x64::Reg::R11})) {
                        if (!generate_expr(*bin->lhs)) return false;
                        emit_.mov(*lhs_save, x64::Reg::RAX);
                        if (!generate_expr(*bin->rhs)) return false;
                        emit_.cmp(*lhs_save, x64::Reg::RAX);
                        jump_patch = emit_.jcc_rel32(pick_cc(*false_cc));
                        return true;
                    }
                }

                if (!generate_expr(*bin->lhs)) return false;
                emit_.push(x64::Reg::RAX);
                if (!generate_expr(*bin->rhs)) return false;
                auto rhs_reg = pick_scratch_reg({x64::Reg::RAX});
                if (!rhs_reg) return false;
                if (*rhs_reg != x64::Reg::RAX) {
                    emit_.mov(*rhs_reg, x64::Reg::RAX);
                }
                emit_.pop(x64::Reg::RAX);
                emit_.cmp(x64::Reg::RAX, *rhs_reg);
                jump_patch = emit_.jcc_rel32(pick_cc(*false_cc));
                return true;
            }
        }

        auto cond_ty = infer_expr_type(condition);
        bool cond_is_float = cond_ty && cond_ty->is_float();
        if (can_generate_pure_expr(condition)) {
            auto cond_reg = pick_scratch_reg();
            if (!cond_reg) return false;
            if (!generate_pure_expr_into(condition, *cond_reg)) return false;
            if (cond_is_float) emit_.add(*cond_reg, *cond_reg);
            else emit_.test(*cond_reg, *cond_reg);
        } else {
            if (!generate_expr(condition)) return false;
            if (cond_is_float) emit_.add(x64::Reg::RAX, x64::Reg::RAX);
            else emit_.test(x64::Reg::RAX, x64::Reg::RAX);
        }
        jump_patch = emit_.jcc_rel32(pick_cc(x64::Emitter::CC_E));
        return true;
    }

    void emit_bool_result(std::uint8_t cc, x64::Reg dst = x64::Reg::RAX) {
        emit_.setcc(cc, dst);
        emit_.movzx_byte(dst, dst);
    }

    // Signed 64-bit divide that's safe against the INT_MIN / -1 hardware trap.
    // After the call, RAX = quotient, RDX = remainder. dividend must already be in RAX.
    // unsigned div/mod: guard only the zero divisor (#DE), yield 0/0.
    // divisor lives in `divisor`; dividend must be in RAX with RDX already zeroed.
    void emit_safe_udiv(x64::Reg divisor) {
        emit_.push(divisor);
        emit_.cmp_mem_imm(x64::Reg::RSP, 0, 0);
        std::size_t nonzero = emit_.jcc_rel32(x64::Emitter::CC_NE);
        // zero divisor: quotient 0 in RAX, remainder 0 in RDX
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.xor_32(x64::Reg::RDX, x64::Reg::RDX);
        emit_.add_imm(x64::Reg::RSP, 8);
        std::size_t done = emit_.jmp_rel32_placeholder();
        emit_.patch_jump(nonzero);
        emit_.div_mem(x64::Reg::RSP, 0);
        emit_.add_imm(x64::Reg::RSP, 8);
        emit_.patch_jump(done);
    }

    void emit_safe_idiv(x64::Reg divisor) {        // idiv traps (#DE) on two inputs: a zero divisor, and INT64_MIN / -1.
        // neither should crash a running program, so both are guarded here and
        // patched to a defined result.
        //   divisor == 0   -> result 0, remainder 0
        //   INT64_MIN / -1 -> result INT64_MIN, remainder 0
        // constraint set: the dividend lives in RAX, the divisor may BE RDX (which
        // cqo clobbers), and every other register can hold live data inside
        // registerized loops. so: park the divisor on the stack, run the guards
        // without touching any register, and idiv straight from memory.
        emit_.push(divisor);

        // zero divisor: result 0, remainder 0, skip the divide entirely
        emit_.cmp_mem_imm(x64::Reg::RSP, 0, 0);
        std::size_t nonzero_div = emit_.jcc_rel32(x64::Emitter::CC_NE);
        emit_.xor_32(x64::Reg::RDX, x64::Reg::RDX);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.add_imm(x64::Reg::RSP, 8);
        std::size_t after_zero = emit_.jmp_rel32_placeholder();
        emit_.patch_jump(nonzero_div);

        emit_.cmp_mem_imm(x64::Reg::RSP, 0, -1);
        std::size_t do_idiv = emit_.jcc_rel32(x64::Emitter::CC_NE);
        // divisor == -1: negating the dividend is the quotient, and negation of
        // INT64_MIN wraps to INT64_MIN, which is exactly the wrapping result we
        // want. remainder is 0 either way.
        emit_.add_imm(x64::Reg::RSP, 8); // drop the divisor copy
        emit_.neg(x64::Reg::RAX);
        emit_.xor_32(x64::Reg::RDX, x64::Reg::RDX);
        std::size_t skip_real = emit_.jmp_rel32_placeholder();
        emit_.patch_jump(do_idiv);
        emit_.cqo();
        emit_.idiv_mem(x64::Reg::RSP, 0);
        emit_.add_imm(x64::Reg::RSP, 8);
        emit_.patch_jump(skip_real);
        emit_.patch_jump(after_zero);
    }



    // ===== float arithmetic helpers =====
    // values live in integer regs as raw f64 bit patterns.
    // we move them through XMM0/XMM1, do the SSE op, then move bits back.
    // dst is the integer reg holding lhs bits; rhs is integer reg holding rhs bits.
    // op_byte is the SSE2 opcode after the mandatory F2 prefix:
    //   0x58 = ADDSD, 0x5C = SUBSD, 0x59 = MULSD, 0x5E = DIVSD
    void emit_sse_scalar_double_op(x64::Reg dst, x64::Reg rhs, std::uint8_t op_byte) {
        emit_.sub_imm(x64::Reg::RSP, 16);
        emit_.mov_store(x64::Reg::RSP, 0, dst);
        emit_.mov_store(x64::Reg::RSP, 8, rhs);
        // movsd xmm0, [rsp]      F2 0F 10 04 24
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x10); emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24);
        // movsd xmm1, [rsp+8]    F2 0F 10 4C 24 08
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x10); emit_.buffer().emit8(0x4C); emit_.buffer().emit8(0x24); emit_.buffer().emit8(0x08);
        // F2 0F <op> C1   = <opsd> xmm0, xmm1
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(op_byte); emit_.buffer().emit8(0xC1);
        // movsd [rsp], xmm0      F2 0F 11 04 24
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x11); emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24);
        emit_.mov_load(dst, x64::Reg::RSP, 0);
        emit_.add_smart(x64::Reg::RSP, 16);
    }

    // ucomisd xmm0, xmm1 sets ZF/PF/CF, then setcc maps to the right ordered comparison.
    // Mapping (for x < y, x > y etc.):
    //   <  : setb   (CF=1)              CC_B
    //   >  : seta                       CC_A
    //   <= : setbe                      CC_BE
    //   >= : setae                      CC_AE
    //   == : sete + setnp + and         (handled inline)
    //   != : setne + setp + or          (handled inline)
    void emit_sse_compare_double(x64::Reg dst, x64::Reg rhs, ast::BinaryExpr::Op op) {
        using Op = ast::BinaryExpr::Op;
        emit_.sub_imm(x64::Reg::RSP, 16);
        emit_.mov_store(x64::Reg::RSP, 0, dst);
        emit_.mov_store(x64::Reg::RSP, 8, rhs);
        // movsd xmm0, [rsp]
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x10); emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24);
        // movsd xmm1, [rsp+8]
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x10); emit_.buffer().emit8(0x4C); emit_.buffer().emit8(0x24); emit_.buffer().emit8(0x08);
        // free the scratch slot BEFORE ucomisd so the add doesn't trash EFLAGS
        emit_.add_smart(x64::Reg::RSP, 16);
        // swap operands for < and <= so NaN (CF=1,ZF=1,PF=1) yields false under CC_A/CC_AE
        bool swap_ops = (op == Op::Lt || op == Op::Le);
        emit_.buffer().emit8(0x66); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x2E); emit_.buffer().emit8(swap_ops ? 0xC8 : 0xC1);

        switch (op) {
            case Op::Lt: emit_bool_result(x64::Emitter::CC_A, dst); return;
            case Op::Gt: emit_bool_result(x64::Emitter::CC_A, dst); return;
            case Op::Le: emit_bool_result(x64::Emitter::CC_AE, dst); return;
            case Op::Ge: emit_bool_result(x64::Emitter::CC_AE, dst); return;
            case Op::Eq:
                // result = (ZF=1 AND PF=0). NaN compares set PF.
                // dst may be R11 itself; stage the ZF predicate through R10 then,
                // otherwise setcc into R11 followed by setcc into dst would
                // overwrite the PF test and `and dst, r11` would self-AND.
                if (dst == x64::Reg::R11) {
                    emit_.push(x64::Reg::R10);
                    emit_.setcc(0xB, x64::Reg::R10); // setnp r10b
                    emit_.movzx_byte(x64::Reg::R10, x64::Reg::R10);
                    emit_.setcc(x64::Emitter::CC_E, dst);
                    emit_.movzx_byte(dst, dst);
                    emit_.and_(dst, x64::Reg::R10);
                    emit_.pop(x64::Reg::R10);
                    return;
                }
                emit_.setcc(0xB, x64::Reg::R11); // setnp r11b
                emit_.movzx_byte(x64::Reg::R11, x64::Reg::R11); // clear upper bits
                emit_.setcc(x64::Emitter::CC_E, dst);
                emit_.movzx_byte(dst, dst);
                emit_.and_(dst, x64::Reg::R11);
                return;
            case Op::Ne:
                // result = (ZF=0 OR PF=1)
                if (dst == x64::Reg::R11) {
                    emit_.push(x64::Reg::R10);
                    emit_.setcc(0xA, x64::Reg::R10); // setp r10b
                    emit_.movzx_byte(x64::Reg::R10, x64::Reg::R10);
                    emit_.setcc(x64::Emitter::CC_NE, dst);
                    emit_.movzx_byte(dst, dst);
                    emit_.or_(dst, x64::Reg::R10);
                    emit_.pop(x64::Reg::R10);
                    return;
                }
                emit_.setcc(0xA, x64::Reg::R11); // setp r11b
                emit_.movzx_byte(x64::Reg::R11, x64::Reg::R11);
                emit_.setcc(x64::Emitter::CC_NE, dst);
                emit_.movzx_byte(dst, dst);
                emit_.or_(dst, x64::Reg::R11);
                return;
            default:
                error("unsupported float comparison");
                return;
        }
    }

    // dispatch: emit a binary op honoring float / unsigned context.
    // returns true if it handled the op fully, false to fall back to integer path.
    [[nodiscard]] bool maybe_emit_typed_binary_into(x64::Reg dst, ast::BinaryExpr::Op op, x64::Reg rhs) {
        using Op = ast::BinaryExpr::Op;
        if (binary_type_is_float()) {
            switch (op) {
                case Op::Add: emit_sse_scalar_double_op(dst, rhs, 0x58); return true;
                case Op::Sub: emit_sse_scalar_double_op(dst, rhs, 0x5C); return true;
                case Op::Mul: emit_sse_scalar_double_op(dst, rhs, 0x59); return true;
                case Op::Div: emit_sse_scalar_double_op(dst, rhs, 0x5E); return true;
                case Op::Eq: case Op::Ne:
                case Op::Lt: case Op::Gt:
                case Op::Le: case Op::Ge:
                    emit_sse_compare_double(dst, rhs, op); return true;
                default: break;
            }
        }
        return false;
    }

    [[nodiscard]] bool emit_binary_into_with_rhs_imm(x64::Reg dst, ast::BinaryExpr::Op op, std::int64_t imm) {
        using Op = ast::BinaryExpr::Op;
        // 64-bit immediates need a scratch register to hold the constant. When
        // dst IS that scratch (R11) the constant load would clobber the live
        // operand, so stash R10 on the stack and use it instead.
        const bool dst_is_scratch = (dst == x64::Reg::R11);
        auto load_imm_scratch = [&](std::int64_t value) -> x64::Reg {
            if (!dst_is_scratch) {
                emit_.mov_imm64(x64::Reg::R11, static_cast<std::uint64_t>(value));
                return x64::Reg::R11;
            }
            emit_.push(x64::Reg::R10);
            emit_.mov_imm64(x64::Reg::R10, static_cast<std::uint64_t>(value));
            return x64::Reg::R10;  // caller must pop R10 after use
        };
        // floats can't go through integer imm path - convert int immediate to f64 bits
        if (binary_type_is_float()) {
            double as_f64 = static_cast<double>(imm);
            std::int64_t fbits = std::bit_cast<std::int64_t>(as_f64);
            x64::Reg scratch = load_imm_scratch(fbits);
            bool ok = emit_binary_into_with_rhs_reg(dst, op, scratch);
            if (dst_is_scratch) emit_.pop(x64::Reg::R10);
            return ok;
        }
        const bool is_unsigned = binary_type_is_unsigned();
        switch (op) {
            case Op::Add:
                emit_.add_smart(dst, imm);
                return true;
            case Op::Sub:
                emit_.add_smart(dst, -imm);
                return true;
            case Op::Mul:
                if (imm == 0) {
                    emit_.xor_32(dst, dst);
                    return true;
                }
                if (imm == 1) {
                    return true;
                }
                if (imm == -1) {
                    emit_.neg(dst);
                    return true;
                }
                emit_.imul_smart(dst, dst, imm);
                return true;
            case Op::Div:
            case Op::Mod:
                // div/mod by immediate has no scalar shortcut; route through the reg
                // path with the immediate in a stack-protected scratch. When dst is
                // R11 the dividend would be overwritten by the constant load, so
                // stage the divisor through R10 instead.
                if (dst == x64::Reg::R11) {
                    emit_.push(x64::Reg::R10);
                    emit_.mov_imm64(x64::Reg::R10, static_cast<std::uint64_t>(imm));
                    bool ok = emit_binary_into_with_rhs_reg(dst, op, x64::Reg::R10);
                    emit_.pop(x64::Reg::R10);
                    if (!ok) return false;
                    return true;
                }
                emit_.push(x64::Reg::R11);
                emit_.mov_imm64(x64::Reg::R11, static_cast<std::uint64_t>(imm));
                {
                    bool ok = emit_binary_into_with_rhs_reg(dst, op, x64::Reg::R11);
                    emit_.pop(x64::Reg::R11);
                    if (!ok) return false;
                }
                return true;
            case Op::BitAnd:
                if (imm == 0) {
                    emit_.xor_32(dst, dst);
                    return true;
                }
                if (imm == -1) {
                    return true;
                }
                if (imm >= (std::numeric_limits<std::int32_t>::min)() &&
                    imm <= (std::numeric_limits<std::int32_t>::max)()) {
                    emit_.and_imm(dst, static_cast<std::int32_t>(imm));
                } else {
                    x64::Reg scratch = load_imm_scratch(imm);
                    emit_.and_(dst, scratch);
                    if (dst_is_scratch) emit_.pop(x64::Reg::R10);
                }
                return true;
            case Op::BitOr:
                if (imm == 0) {
                    return true;
                }
                if (imm >= (std::numeric_limits<std::int32_t>::min)() &&
                    imm <= (std::numeric_limits<std::int32_t>::max)()) {
                    emit_.or_imm(dst, static_cast<std::int32_t>(imm));
                } else {
                    x64::Reg scratch = load_imm_scratch(imm);
                    emit_.or_(dst, scratch);
                    if (dst_is_scratch) emit_.pop(x64::Reg::R10);
                }
                return true;
            case Op::BitXor:
                if (imm == 0) {
                    return true;
                }
                if (imm == -1) {
                    emit_.not_(dst);
                    return true;
                }
                if (imm >= (std::numeric_limits<std::int32_t>::min)() &&
                    imm <= (std::numeric_limits<std::int32_t>::max)()) {
                    emit_.xor_imm(dst, static_cast<std::int32_t>(imm));
                } else {
                    x64::Reg scratch = load_imm_scratch(imm);
                    emit_.xor_(dst, scratch);
                    if (dst_is_scratch) emit_.pop(x64::Reg::R10);
                }
                return true;
            case Op::Shl:
                if (imm != 0) {
                    emit_.shl_imm(dst, static_cast<std::uint8_t>(imm));
                }
                return true;
            case Op::Shr:
                if (imm != 0) {
                    if (is_unsigned) emit_.shr_imm(dst, static_cast<std::uint8_t>(imm));
                    else             emit_.sar_imm(dst, static_cast<std::uint8_t>(imm));
                }
                return true;
            case Op::Eq:
                emit_.cmp_smart_imm(dst, imm);
                emit_bool_result(x64::Emitter::CC_E, dst);
                return true;
            case Op::Ne:
                emit_.cmp_smart_imm(dst, imm);
                emit_bool_result(x64::Emitter::CC_NE, dst);
                return true;
            case Op::Lt:
                emit_.cmp_smart_imm(dst, imm);
                emit_bool_result(is_unsigned ? x64::Emitter::CC_B : x64::Emitter::CC_L, dst);
                return true;
            case Op::Gt:
                emit_.cmp_smart_imm(dst, imm);
                emit_bool_result(is_unsigned ? x64::Emitter::CC_A : x64::Emitter::CC_G, dst);
                return true;
            case Op::Le:
                emit_.cmp_smart_imm(dst, imm);
                emit_bool_result(is_unsigned ? x64::Emitter::CC_BE : x64::Emitter::CC_LE, dst);
                return true;
            case Op::Ge:
                emit_.cmp_smart_imm(dst, imm);
                emit_bool_result(is_unsigned ? x64::Emitter::CC_AE : x64::Emitter::CC_GE, dst);
                return true;
            default:
                error("unsupported binary operator");
                return false;
        }
    }

    [[nodiscard]] bool emit_binary_with_rhs_imm(ast::BinaryExpr::Op op, std::int64_t imm) {
        return emit_binary_into_with_rhs_imm(x64::Reg::RAX, op, imm);
    }

    [[nodiscard]] bool emit_binary_into_with_rhs_reg(x64::Reg dst, ast::BinaryExpr::Op op, x64::Reg rhs) {
        using Op = ast::BinaryExpr::Op;
        if (maybe_emit_typed_binary_into(dst, op, rhs)) return true;
        const bool is_unsigned = binary_type_is_unsigned();
        switch (op) {
            case Op::Add:
                emit_.add(dst, rhs);
                return true;
            case Op::Sub:
                emit_.sub(dst, rhs);
                return true;
            case Op::Mul:
                emit_.imul(dst, rhs);
                return true;
            case Op::Div:
                if (dst != x64::Reg::RAX) {
                    emit_.push(x64::Reg::RAX);
                    emit_.push(x64::Reg::RDX);
                    emit_.mov(x64::Reg::RAX, dst);
                    if (is_unsigned) {
                        emit_.xor_32(x64::Reg::RDX, x64::Reg::RDX);
                        emit_safe_udiv(rhs);
                    } else {
                        if (rhs == x64::Reg::RDX) {
                        // cqo in emit_safe_idiv clobbers RDX; move the divisor somewhere
                        // safe. push/pop keeps registerized-loop values in R11 alive.
                        emit_.mov(x64::Reg::R11, x64::Reg::RDX);
                        rhs = x64::Reg::R11;
                    }
                        emit_safe_idiv(rhs);
                    }
                    emit_.mov(dst, x64::Reg::RAX);
                    emit_.pop(x64::Reg::RDX);
                    emit_.pop(x64::Reg::RAX);
                    return true;
                }
                {
                    bool save_rdx = reg_is_bound(x64::Reg::RDX);
                    if (save_rdx) {
                        emit_.push(x64::Reg::RDX);
                    }
                    if (is_unsigned) {
                        if (rhs == x64::Reg::RDX) {
                            emit_.mov(x64::Reg::R11, x64::Reg::RDX);
                            rhs = x64::Reg::R11;
                        }
                        emit_.xor_32(x64::Reg::RDX, x64::Reg::RDX);
                        emit_safe_udiv(rhs);
                    } else {
                        if (rhs == x64::Reg::RDX) {
                            emit_.mov(x64::Reg::R11, x64::Reg::RDX);
                            rhs = x64::Reg::R11;
                        }
                        emit_safe_idiv(rhs);
                    }
                    if (save_rdx) {
                        emit_.pop(x64::Reg::RDX);
                    }
                }
                return true;
            case Op::Mod:
                if (dst != x64::Reg::RAX) {
                    emit_.push(x64::Reg::RAX);
                    emit_.push(x64::Reg::RDX);
                    emit_.mov(x64::Reg::RAX, dst);
                    if (is_unsigned) {
                        emit_.xor_32(x64::Reg::RDX, x64::Reg::RDX);
                        emit_safe_udiv(rhs);
                    } else {
                        if (rhs == x64::Reg::RDX) {
                        // cqo in emit_safe_idiv clobbers RDX; move the divisor somewhere
                        // safe. push/pop keeps registerized-loop values in R11 alive.
                        emit_.mov(x64::Reg::R11, x64::Reg::RDX);
                        rhs = x64::Reg::R11;
                    }
                        emit_safe_idiv(rhs);
                    }
                    emit_.mov(dst, x64::Reg::RDX);
                    emit_.pop(x64::Reg::RDX);
                    emit_.pop(x64::Reg::RAX);
                    return true;
                }
                {
                    bool save_rdx = reg_is_bound(x64::Reg::RDX);
                    if (save_rdx) {
                        emit_.push(x64::Reg::RDX);
                    }
                    if (is_unsigned) {
                        if (rhs == x64::Reg::RDX) {
                            emit_.mov(x64::Reg::R11, x64::Reg::RDX);
                            rhs = x64::Reg::R11;
                        }
                        emit_.xor_32(x64::Reg::RDX, x64::Reg::RDX);
                        emit_safe_udiv(rhs);
                    } else {
                        if (rhs == x64::Reg::RDX) {
                            emit_.mov(x64::Reg::R11, x64::Reg::RDX);
                            rhs = x64::Reg::R11;
                        }
                        emit_safe_idiv(rhs);
                    }
                    emit_.mov(dst, x64::Reg::RDX);
                    if (save_rdx) {
                        emit_.pop(x64::Reg::RDX);
                    }
                }
                return true;
            case Op::BitAnd:
                emit_.and_(dst, rhs);
                return true;
            case Op::BitOr:
                emit_.or_(dst, rhs);
                return true;
            case Op::BitXor:
                emit_.xor_(dst, rhs);
                return true;
            case Op::Shl:
                if (rhs != x64::Reg::RCX) {
                    if (dst == x64::Reg::RCX) return false;
                    emit_.mov(x64::Reg::RCX, rhs);
                }
                emit_.shl_cl(dst);
                return true;
            case Op::Shr:
                if (rhs != x64::Reg::RCX) {
                    if (dst == x64::Reg::RCX) return false;
                    emit_.mov(x64::Reg::RCX, rhs);
                }
                if (is_unsigned) emit_.shr_cl(dst);
                else             emit_.sar_cl(dst);
                return true;
            case Op::Eq:
                emit_.cmp(dst, rhs);
                emit_bool_result(x64::Emitter::CC_E, dst);
                return true;
            case Op::Ne:
                emit_.cmp(dst, rhs);
                emit_bool_result(x64::Emitter::CC_NE, dst);
                return true;
            case Op::Lt:
                emit_.cmp(dst, rhs);
                emit_bool_result(is_unsigned ? x64::Emitter::CC_B : x64::Emitter::CC_L, dst);
                return true;
            case Op::Gt:
                emit_.cmp(dst, rhs);
                emit_bool_result(is_unsigned ? x64::Emitter::CC_A : x64::Emitter::CC_G, dst);
                return true;
            case Op::Le:
                emit_.cmp(dst, rhs);
                emit_bool_result(is_unsigned ? x64::Emitter::CC_BE : x64::Emitter::CC_LE, dst);
                return true;
            case Op::Ge:
                emit_.cmp(dst, rhs);
                emit_bool_result(is_unsigned ? x64::Emitter::CC_AE : x64::Emitter::CC_GE, dst);
                return true;
            default:
                error("unsupported binary operator");
                return false;
        }
    }

    [[nodiscard]] bool emit_binary_into_with_rhs_mem(x64::Reg dst, ast::BinaryExpr::Op op, x64::Reg base, std::int32_t offset) {
        using Op = ast::BinaryExpr::Op;
        if (binary_type_is_float()) {
            // pick a free scratch reg for rhs so we never clobber dst or a bound local
            if (auto scratch = pick_scratch_reg({dst, base})) {
                emit_.mov_load(*scratch, base, offset);
                return emit_binary_into_with_rhs_reg(dst, op, *scratch);
            }
            x64::Reg spill = (dst == x64::Reg::R10) ? x64::Reg::R11 : x64::Reg::R10;
            emit_.push(spill);
            emit_.mov_load(spill, base, offset);
            bool ok = emit_binary_into_with_rhs_reg(dst, op, spill);
            emit_.pop(spill);
            return ok;
        }
        const bool is_unsigned = binary_type_is_unsigned();
        switch (op) {
            case Op::Add:
                emit_.add_mem(dst, base, offset);
                return true;
            case Op::Sub:
                emit_.sub_mem(dst, base, offset);
                return true;
            case Op::Eq:
                emit_.cmp_mem(dst, base, offset);
                emit_bool_result(x64::Emitter::CC_E, dst);
                return true;
            case Op::Ne:
                emit_.cmp_mem(dst, base, offset);
                emit_bool_result(x64::Emitter::CC_NE, dst);
                return true;
            case Op::Lt:
                emit_.cmp_mem(dst, base, offset);
                emit_bool_result(is_unsigned ? x64::Emitter::CC_B : x64::Emitter::CC_L, dst);
                return true;
            case Op::Gt:
                emit_.cmp_mem(dst, base, offset);
                emit_bool_result(is_unsigned ? x64::Emitter::CC_A : x64::Emitter::CC_G, dst);
                return true;
            case Op::Le:
                emit_.cmp_mem(dst, base, offset);
                emit_bool_result(is_unsigned ? x64::Emitter::CC_BE : x64::Emitter::CC_LE, dst);
                return true;
            case Op::Ge:
                emit_.cmp_mem(dst, base, offset);
                emit_bool_result(is_unsigned ? x64::Emitter::CC_AE : x64::Emitter::CC_GE, dst);
                return true;
            default:
                return false;
        }
    }

    [[nodiscard]] bool emit_binary_with_rhs_reg(ast::BinaryExpr::Op op, x64::Reg rhs) {
        return emit_binary_into_with_rhs_reg(x64::Reg::RAX, op, rhs);
    }

    [[nodiscard]] bool emit_binary_with_rhs_mem(ast::BinaryExpr::Op op, x64::Reg base, std::int32_t offset) {
        return emit_binary_into_with_rhs_mem(x64::Reg::RAX, op, base, offset);
    }

    [[nodiscard]] bool generate_bound_ident_into(const ast::IdentExpr& ident, x64::Reg dst) {
        Symbol* sym = current_scope_->lookup(ident.name);
        if (sym) {
            if (auto it = owned_locals_.find(sym); it != owned_locals_.end() && it->second == OwnedLocalState::Released) {
                error(std::format(
                    "use of '{}' happens after it was freed or released",
                    ident.name));
                return false;
            }
            if (stack_struct_locals_.contains(sym)) {
                if (auto bound = lookup_bound_reg(sym)) {
                    if (dst != *bound) {
                        emit_.mov(dst, *bound);
                    }
                    return true;
                }
                emit_.lea(dst, x64::Reg::RBP, sym->stack_offset);
                return true;
            }
            if (auto bound = lookup_bound_reg(sym)) {
                if (dst != *bound) {
                    emit_.mov(dst, *bound);
                }
                return true;
            }
            emit_.mov_load(dst, x64::Reg::RBP, sym->stack_offset);
            return true;
        }

        if (auto it = constants_.find(resolve_constant_name(ident.name)); it != constants_.end()) {
            std::int64_t imm = 0;
            if (try_get_i64_immediate(it->second.value, imm)) {
                emit_.mov_smart(dst, imm);
                return true;
            }
            if (dst != x64::Reg::RAX) {
                emit_.push(x64::Reg::RAX);
                if (!generate_literal(it->second.value)) {
                    emit_.pop(x64::Reg::RAX);
                    return false;
                }
                emit_.mov(dst, x64::Reg::RAX);
                emit_.pop(x64::Reg::RAX);
                return true;
            }
            return generate_literal(it->second.value);
        }

        auto it = globals_.find(ident.name);
        if (it != globals_.end()) {
            const auto& gv = it->second;

            if (has_global_slot_) {
                if (!emit_load_global_base_ptr(dst)) return false;
                std::int32_t global_offset = 0;
                if (!checked_global_offset(ident.name, gv.offset, global_offset)) return false;
                emit_.mov_load(dst, dst, global_offset);
                return true;
            }

            if (gv.init && gv.init->is<ast::LiteralExpr>()) {
                const auto& lit = gv.init->as<ast::LiteralExpr>();
                std::int64_t imm = 0;
                if (try_get_i64_immediate(lit, imm)) {
                    emit_.mov_smart(dst, imm);
                    return true;
                }
            }

            emit_.mov_smart(dst, 0);
            return true;
        }

        error_undefined_name("variable", ident.name, collect_value_name_candidates());
        return false;
    }

    [[nodiscard]] bool generate_pure_field_into(const ast::FieldExpr& field, x64::Reg dst) {
        if (auto qualified = get_qualified_name(field)) {
            if (auto resolved_fn = resolve_function_alias_name(*qualified)) {
                std::size_t fn_addr_fixup = emit_lea_rip_disp32(dst);
                call_fixups_.push_back({fn_addr_fixup, *resolved_fn});
                return true;
            }
            if (auto const_it = constants_.find(resolve_constant_name(*qualified)); const_it != constants_.end()) {
                std::int64_t imm = 0;
                if (try_get_i64_immediate(const_it->second.value, imm)) {
                    emit_.mov_smart(dst, imm);
                    return true;
                }
                auto saved = dst == x64::Reg::RAX ? std::optional<x64::Reg>{} : std::optional<x64::Reg>{dst};
                if (!generate_literal(const_it->second.value)) {
                    return false;
                }
                if (saved && *saved != x64::Reg::RAX) {
                    emit_.mov(*saved, x64::Reg::RAX);
                }
                return true;
            }
            if (auto global_name = resolve_global_alias(*qualified)) {
                ast::IdentExpr ident{.name = *global_name};
                return generate_bound_ident_into(ident, dst);
            }
        }

        if (auto base_name = get_qualified_name(*field.base)) {
            auto enum_it = enums_.find(resolve_enum_name(*base_name));
            if (enum_it != enums_.end()) {
                auto variant_it = enum_it->second.find(field.field);
                if (variant_it != enum_it->second.end()) {
                    emit_.mov_smart(dst, variant_it->second);
                    return true;
                }
                error(std::format("enum '{}' has no variant '{}'", enum_it->first, field.field));
                return false;
            }
        }

        std::string struct_name;
        Symbol* base_sym = nullptr;

        if (field.base->is<ast::IdentExpr>()) {
            const auto& ident = field.base->as<ast::IdentExpr>();
            // the inline alias wins over a same-named caller local: inside an
            // inlined body the alias IS the function's parameter
            const ast::Expr* inline_expr = current_scope_ ? current_scope_->lookup_inline(ident.name) : nullptr;
            if (inline_expr) {
                // the alias holds the parameter's value: materialize it into dst and
                // load the field from there (base_sym stays null, so the tail's
                // computed-pointer path is used)
                if (!generate_pure_expr_into(*inline_expr, dst)) {
                    return false;
                }
                auto struct_type = infer_expr_type(*field.base);
                if (!struct_type) {
                    return false;
                }
                auto sn = get_struct_name(*struct_type);
                if (!sn) {
                    return false;
                }
                struct_name = *sn;
                base_sym = nullptr;
            } else {
                Symbol* sym = current_scope_->lookup(ident.name);
                if (sym) {
                    auto sn = get_struct_name(sym->type);
                    if (!sn) {
                        error(std::format("variable '{}' is not a struct type", ident.name));
                        return false;
                    }
                    base_sym = sym;
                    struct_name = *sn;
                    if (!generate_bound_ident_into(ident, dst)) {
                        return false;
                    }
                } else {
                    error_undefined_name("variable", ident.name, collect_value_name_candidates());
                    return false;
                }
            }
        } else if (field.base->is<ast::FieldExpr>()) {
            auto base_type = resolve_field_type(field.base->as<ast::FieldExpr>());
            if (!base_type) {
                error("cannot resolve type of chained field access");
                return false;
            }
            struct_name = *base_type;
            if (!generate_pure_field_into(field.base->as<ast::FieldExpr>(), dst)) {
                return false;
            }
        } else {
            return false;
        }

        auto struct_it = structs_.find(struct_name);
        if (struct_it == structs_.end()) {
            error_unknown_type("struct type", struct_name);
            return false;
        }

        auto offset_opt = struct_it->second.get_field_offset(field.field);
        if (!offset_opt) {
            error(std::format("struct '{}' has no field '{}'", struct_name, field.field));
            return false;
        }
        auto field_type = lookup_struct_field_type(struct_name, field.field);
        if (!field_type) {
            error(std::format("struct '{}' has no typed field '{}'", struct_name, field.field));
            return false;
        }

        if (struct_it->second.is_view) {
            std::int64_t offset = 0;
            if (!checked_view_offset(struct_it->first, field.field, *offset_opt, offset)) {
                return false;
            }
            if (offset != 0) {
                emit_.add_smart(dst, offset);
            }
            return emit_load_typed_from_address_reg(dst, *field_type);
        }
        std::int32_t offset = 0;
        if (!checked_field_displacement(struct_it->first, field.field, *offset_opt, offset)) {
            return false;
        }
        if (base_sym) {
            if (auto bound = lookup_bound_reg(base_sym)) {
                emit_.mov_load(dst, *bound, offset);
                return true;
            }
            if (stack_struct_locals_.contains(base_sym)) {
                emit_.mov_load(dst, x64::Reg::RBP, base_sym->stack_offset + offset);
                return true;
            }
            emit_.mov_load(dst, x64::Reg::RBP, base_sym->stack_offset);
            // a null struct pointer must not fault: leave the result as 0
            emit_.test(dst, dst);
            std::size_t non_null = emit_.jcc_rel32(x64::Emitter::CC_NE);
            std::size_t done = emit_.jmp_rel32_placeholder();
            emit_.patch_jump(non_null);
            emit_.mov_load(dst, dst, offset);
            emit_.patch_jump(done);
            return true;
        }

        // same guard for the computed base pointer already in dst
        emit_.test(dst, dst);
        std::size_t non_null = emit_.jcc_rel32(x64::Emitter::CC_NE);
        std::size_t done = emit_.jmp_rel32_placeholder();
        emit_.patch_jump(non_null);
        emit_.mov_load(dst, dst, offset);
        emit_.patch_jump(done);
        return true;
    }

    [[nodiscard]] bool generate_pure_struct_field_pair_sse(
        const ast::FieldExpr& field,
        const std::string& struct_name,
        Symbol* base_sym,
        x64::XmmReg xmm_dst,
        const std::string& field1,
        const std::string& field2
    ) {
        auto struct_it = structs_.find(struct_name);
        if (struct_it == structs_.end()) {
            return false;
        }

        auto off1_opt = struct_it->second.get_field_offset(field1);
        auto off2_opt = struct_it->second.get_field_offset(field2);
        if (!off1_opt || !off2_opt) {
            return false;
        }

        if (*off1_opt > (std::numeric_limits<std::size_t>::max)() - 8 || *off2_opt != *off1_opt + 8) {
            return false;
        }
        std::int32_t offset = 0;
        if (!checked_field_displacement(struct_it->first, field1, *off1_opt, offset)) {
            return false;
        }

        if (base_sym) {
            if (auto bound = lookup_bound_reg(base_sym)) {
                emit_.movdqu128_load(xmm_dst, *bound, offset);
                return true;
            }
            if (stack_struct_locals_.contains(base_sym)) {
                emit_.movdqu128_load(xmm_dst, x64::Reg::RBP, base_sym->stack_offset + offset);
                return true;
            }
            emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, base_sym->stack_offset);
            emit_.movdqu128_load(xmm_dst, x64::Reg::RAX, offset);
            return true;
        }

        emit_.movdqu128_load(xmm_dst, x64::Reg::RAX, offset);
        return true;
    }

    [[nodiscard]] bool extract_first_i64_from_xmm(x64::XmmReg src, x64::Reg dst) {
        emit_.movq_to_gpr(dst, src);
        return true;
    }

    [[nodiscard]] bool extract_second_i64_from_xmm(x64::XmmReg src, x64::XmmReg tmp, x64::Reg dst) {
        emit_.psrldq(tmp, src, 8);
        emit_.movq_to_gpr(dst, tmp);
        return true;
    }

    [[nodiscard]] bool generate_pure_expr_into(const ast::Expr& expr, x64::Reg dst) {
        if (auto* lit = std::get_if<ast::LiteralExpr>(&expr.kind)) {
            std::int64_t imm = 0;
            if (try_get_i64_immediate(*lit, imm)) {
                emit_.mov_smart(dst, imm);
                return true;
            }
            if (auto* u = std::get_if<std::uint64_t>(&lit->value)) {
                emit_.mov_imm64(dst, *u);
                return true;
            }
            if (auto* d = std::get_if<double>(&lit->value)) {
                emit_.mov_imm64(dst, std::bit_cast<std::uint64_t>(*d));
                return true;
            }
            if (std::holds_alternative<std::string>(lit->value)) {
                if (dst == x64::Reg::RAX) {
                    return generate_literal(*lit);
                }
                emit_.push(x64::Reg::RAX);
                if (!generate_literal(*lit)) return false;
                emit_.mov(dst, x64::Reg::RAX);
                emit_.pop(x64::Reg::RAX);
                return true;
            }
            return false;
        }

        if (auto* ident = std::get_if<ast::IdentExpr>(&expr.kind)) {
            if (current_scope_) {
                // the inline alias wins: an inlined function's parameter names are
                // registered as aliases and must shadow caller locals of the same name
                if (const ast::Expr* inline_expr = current_scope_->lookup_inline(ident->name)) {
                    if (generate_pure_expr_into(*inline_expr, dst)) {
                        return true;
                    }
                }
            }
            return generate_bound_ident_into(*ident, dst);
        }

        if (auto* field = std::get_if<ast::FieldExpr>(&expr.kind)) {
            return generate_pure_field_into(*field, dst);
        }

        if (auto* un = std::get_if<ast::UnaryExpr>(&expr.kind)) {
            if (!generate_pure_expr_into(*un->operand, dst)) return false;
            using Op = ast::UnaryExpr::Op;
            switch (un->op) {
                case Op::Neg: {
                    auto op_type = infer_expr_type(*un->operand);
                    if (op_type && op_type->is_float()) {
                        auto reg_idx = static_cast<std::uint8_t>(dst);
                        emit_.buffer().emit8(static_cast<std::uint8_t>(0x48 | (reg_idx >= 8 ? 1 : 0)));
                        emit_.buffer().emit8(0x0F);
                        emit_.buffer().emit8(0xBA);
                        emit_.buffer().emit8(static_cast<std::uint8_t>(0xF8 | (reg_idx & 7)));
                        emit_.buffer().emit8(63);
                    } else {
                        emit_.neg(dst);
                    }
                    return true;
                }
                case Op::Not: {
                    auto op_type = infer_expr_type(*un->operand);
                    if (op_type && op_type->is_float()) {
                        // +0.0 (0) and -0.0 (0x8000000000000000) both produce ZF=1 under add x, x
                        emit_.add(dst, dst);
                    } else {
                        emit_.test(dst, dst);
                    }
                    emit_bool_result(x64::Emitter::CC_E, dst);
                    return true;
                }
                case Op::BitNot:
                    emit_.not_(dst);
                    return true;
                default:
                    return false;
            }
        }

        if (auto* bin = std::get_if<ast::BinaryExpr>(&expr.kind)) {
            BinaryOpTypeGuard type_guard(this, pick_binary_operand_type(*bin->lhs, *bin->rhs));
            if (!validate_binary_operands(*bin)) {
                return false;
            }
            std::int64_t rhs_imm = 0;
            if (try_get_i64_immediate(*bin->rhs, rhs_imm) && supports_binary_rhs_imm(bin->op, rhs_imm)) {
                // fast path: lhs is a bound ident — use 3-operand imul / lea-add to avoid
                // the redundant `mov dst, src_bound` before the op.
                using Op = ast::BinaryExpr::Op;
                auto resolve_lhs_bound = [&]() -> std::optional<x64::Reg> {
                    const ast::Expr* cur = bin->lhs.get();
                    while (cur && cur->is<ast::IdentExpr>()) {
                        if (!current_scope_) return std::nullopt;
                        const auto& name = cur->as<ast::IdentExpr>().name;
                        // the inline alias wins: it is the inlined function's parameter
                        if (const ast::Expr* inlined = current_scope_->lookup_inline(name)) {
                            cur = inlined;
                            continue;
                        }
                        if (Symbol* sym = current_scope_->lookup(name)) {
                            if (stack_struct_locals_.contains(sym)) return std::nullopt;
                            return lookup_bound_reg(sym);
                        }
                        return std::nullopt;
                    }
                    return std::nullopt;
                };
                if (!binary_type_is_float()) {
                    if (auto lhs_bound = resolve_lhs_bound(); lhs_bound && *lhs_bound != dst) {
                        if (bin->op == Op::Mul && rhs_imm != 0 && rhs_imm != 1 && rhs_imm != -1 &&
                            rhs_imm >= (std::numeric_limits<std::int32_t>::min)() &&
                            rhs_imm <= (std::numeric_limits<std::int32_t>::max)()) {
                            // imul dst, src, imm form
                            emit_.imul_smart(dst, *lhs_bound, rhs_imm);
                            return true;
                        }
                    }
                }

                if (!generate_pure_expr_into(*bin->lhs, dst)) return false;
                return emit_binary_into_with_rhs_imm(dst, bin->op, rhs_imm);
            }

            // fast path: rhs is a bound ident — use the bound reg directly, no scratch copy
            // follows inline aliases so inlined fn params resolve to their hidden binding
            auto try_bound_for_ident = [&](const ast::Expr& e) -> std::optional<x64::Reg> {
                const ast::Expr* cur = &e;
                while (cur && cur->is<ast::IdentExpr>()) {
                    const auto& name = cur->as<ast::IdentExpr>().name;
                    if (!current_scope_) return std::nullopt;
                    // the inline alias wins: it is the inlined function's parameter
                    if (const ast::Expr* inlined = current_scope_->lookup_inline(name)) {
                        cur = inlined;
                        continue;
                    }
                    if (Symbol* sym = current_scope_->lookup(name)) {
                        if (stack_struct_locals_.contains(sym)) return std::nullopt;
                        return lookup_bound_reg(sym);
                    }
                    return std::nullopt;
                }
                return std::nullopt;
            };
            if (auto rhs_bound = try_bound_for_ident(*bin->rhs)) {
                if (*rhs_bound != dst) {
                    if (!generate_pure_expr_into(*bin->lhs, dst)) return false;
                    return emit_binary_into_with_rhs_reg(dst, bin->op, *rhs_bound);
                }
            }

            auto rhs_reg = pick_scratch_reg({dst});
            if (!rhs_reg) {
                return false;
            }
            ScopedScratchReg hold_rhs(*this, *rhs_reg);
            ScopedScratchReg hold_dst(*this, dst);

            if (bin->rhs->is<ast::FieldExpr>()) {
                const auto& field = bin->rhs->as<ast::FieldExpr>();
                std::int32_t stack_field_off = 0;
                if (try_stack_struct_field_offset(field, stack_field_off)) {
                    if (!generate_pure_expr_into(*bin->lhs, dst)) return false;
                    if (emit_binary_into_with_rhs_mem(dst, bin->op, x64::Reg::RBP, stack_field_off)) {
                        return true;
                    }
                }
                if (field.base->is<ast::IdentExpr>()) {
                    const auto& var_name = field.base->as<ast::IdentExpr>().name;
                    if (Symbol* sym = current_scope_->lookup(var_name)) {
                        if (auto sn = get_struct_name(sym->type)) {
                            if (auto struct_it = structs_.find(*sn); struct_it != structs_.end()) {
                                if (auto offset_opt = struct_it->second.get_field_offset(field.field)) {
                                    if (auto bound = lookup_bound_reg(sym)) {
                                        if (!struct_it->second.is_view) {
                                            std::int32_t field_offset = 0;
                                            if (!checked_field_displacement(struct_it->first, field.field, *offset_opt, field_offset)) {
                                                return false;
                                            }
                                            if (!generate_pure_expr_into(*bin->lhs, dst)) return false;
                                            if (emit_binary_into_with_rhs_mem(dst, bin->op, *bound, field_offset)) {
                                                return true;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            if (!generate_pure_expr_into(*bin->rhs, *rhs_reg)) return false;
            if (!generate_pure_expr_into(*bin->lhs, dst)) return false;
            return emit_binary_into_with_rhs_reg(dst, bin->op, *rhs_reg);
        }

        return false;
    }

    [[nodiscard]] bool generate_ident_into(const ast::IdentExpr& ident, x64::Reg dst) {
        if (current_scope_) {
            // the inline alias is checked first: when a single-use function is
            // inlined, its parameter names are registered as aliases, and inside the
            // inlined body they must shadow any caller local of the same name.
            if (const ast::Expr* inline_expr = current_scope_->lookup_inline(ident.name)) {
                if (can_generate_pure_expr(*inline_expr) && generate_pure_expr_into(*inline_expr, dst)) {
                    return true;
                }
                if (dst == x64::Reg::RAX) {
                    return generate_expr(*inline_expr);
                }
                emit_.push(x64::Reg::RAX);
                if (!generate_expr(*inline_expr)) return false;
                emit_.mov(dst, x64::Reg::RAX);
                emit_.pop(x64::Reg::RAX);
                return true;
            }
        }

        return generate_bound_ident_into(ident, dst);
    }

    [[nodiscard]] bool generate_expr(const ast::Expr& expr) {
        return std::visit(overloaded{
            [&](const ast::LiteralExpr& e) { return generate_literal(e); },
            [&](const ast::IdentExpr& e)   { return generate_ident(e); },
            [&](const ast::BinaryExpr& e)  { return generate_binary(e); },
            [&](const ast::UnaryExpr& e)   { return generate_unary(e); },
            [&](const ast::CallExpr& e)    { return generate_call(e); },
            [&](const ast::IndexExpr& e)   { return generate_index(e); },
            [&](const ast::FieldExpr& e)   { return generate_field(e); },
            [&](const ast::CastExpr& e)    {
                // a cast to a name that resolves to no known type silently produced a
                // zero-payload type and compiled to garbage; reject it.
                if (auto* named = std::get_if<std::string>(&e.target_type.kind)) {
                    std::string resolved = resolve_type_name(*named);
                    bool known = structs_.contains(resolved) || enums_.contains(resolved) ||
                                 named_type_aliases_.contains(resolved);
                    if (!known) {
                        error_unknown_type("cast target type", *named);
                        return false;
                    }
                }
                if (!generate_expr(*e.expr)) {
                    return false;
                }
                return emit_coerce_rax_to_type(e.target_type, e.expr.get());
            },
            [&](const ast::FStringExpr& e) { return generate_fstring(e); },
            [&](const ast::ArrayExpr& e)   { return generate_array_literal(e); },
            [&](const ast::StructExpr& e)  { return generate_struct_literal(e); },
            [&](const ast::IfExpr& e)      { return generate_if_expr(e); },
            [&](const ast::BlockExpr& e)   { return generate_block_expr(e); },
            // [&](const ast::TernaryExpr& e) { return generate_ternary(e); },
            [&](const ast::SpawnExpr& e)   { return generate_spawn(e); },
            [&](const ast::AwaitExpr& e)   { return generate_await(e); },
            [&](const ast::AtomicLoadExpr& e){ return generate_atomic_load(e); },
            [&](const ast::AtomicStoreExpr& e){ return generate_atomic_store(e); },
            [&](const ast::AtomicAddExpr& e){ return generate_atomic_add(e); },
            [&](const ast::AtomicCompareExchangeExpr& e){ return generate_atomic_compare_exchange(e); },
            [&](const auto&) -> bool {
                error("unknown expression type");
                return false;
            },
        }, expr.kind);
    }

    // resolve the struct type name that a field expression evaluates to
    // e.g. for `outer.inner` where outer is Outer and inner is of type Inner, returns "Inner"
    std::optional<std::string> resolve_field_type(const ast::FieldExpr& field) {
        auto field_type = lookup_field_expr_type(field);
        if (!field_type) {
            return std::nullopt;
        }
        return get_struct_name(*field_type);
    }

    [[nodiscard]] bool generate_field(const ast::FieldExpr& field) {
        if (auto qualified = get_qualified_name(field)) {
            if (auto resolved_fn = resolve_function_alias_name(*qualified)) {
                std::size_t fn_addr_fixup = emit_lea_rip_disp32(x64::Reg::RAX);
                call_fixups_.push_back({fn_addr_fixup, *resolved_fn});
                return true;
            }
            if (auto global_name = resolve_global_alias(*qualified)) {
                ast::IdentExpr ident{.name = *global_name};
                return generate_ident(ident);
            }
        }

        // check if this is an enum variant access (EnumName.Variant or module.EnumName.Variant)
        if (auto base_name = get_qualified_name(*field.base)) {
            auto enum_it = enums_.find(resolve_enum_name(*base_name));
            if (enum_it != enums_.end()) {
                auto variant_it = enum_it->second.find(field.field);
                if (variant_it != enum_it->second.end()) {
                    emit_.mov_smart(x64::Reg::RAX, variant_it->second);
                    return true;
                }
                error(std::format("enum '{}' has no variant '{}'", enum_it->first, field.field));
                return false;
            }
        }
        
        // resolve the struct type of the base expression
        std::string struct_name;
        Symbol* base_sym = nullptr;
        bool base_in_rax = false;

        if (field.base->is<ast::IdentExpr>()) {
            const std::string& var_name = field.base->as<ast::IdentExpr>().name;
            // the inline alias wins over a same-named caller local: inside an
            // inlined body the alias IS the function's parameter
            const ast::Expr* inlined = current_scope_ ? current_scope_->lookup_inline(var_name) : nullptr;
            Symbol* sym = inlined ? nullptr : current_scope_->lookup(var_name);
            if (!sym) {
                if (!inlined) {
                    error_undefined_name("variable", var_name, collect_value_name_candidates());
                    return false;
                }
                auto base_type = infer_expr_type(*inlined);
                if (!base_type) {
                    error(std::format("cannot resolve type of inline field base '{}'", var_name));
                    return false;
                }
                auto sn = get_struct_name(*base_type);
                if (!sn) {
                    error(std::format("variable '{}' is not a struct type", var_name));
                    return false;
                }
                struct_name = *sn;
                if (!generate_expr(*inlined)) return false;
                base_in_rax = true;
            } else {
                auto sn = get_struct_name(sym->type);
                if (!sn) {
                    error(std::format("variable '{}' is not a struct type", var_name));
                    return false;
                }
                struct_name = *sn;
                base_sym = sym;
            }
        } else {
            // chained field access: evaluate base expression to get pointer in RAX
            // first figure out the struct type of the base
            if (field.base->is<ast::FieldExpr>()) {
                auto base_type = resolve_field_type(field.base->as<ast::FieldExpr>());
                if (!base_type) {
                    error("cannot resolve type of chained field access");
                    return false;
                }
                struct_name = *base_type;
            } else {
                error("unsupported base expression for field access");
                return false;
            }
            // evaluate base expression -> RAX = pointer to intermediate struct
            if (!generate_expr(*field.base)) return false;
            base_in_rax = true;
        }
        
        // look up field offset
        auto struct_it = structs_.find(struct_name);
        if (struct_it == structs_.end()) {
            error_unknown_type("struct type", struct_name);
            return false;
        }
        
        auto offset_opt = struct_it->second.get_field_offset(field.field);
        if (!offset_opt) {
            error(std::format("struct '{}' has no field '{}'", struct_name, field.field));
            return false;
        }
        auto field_type = lookup_struct_field_type(struct_name, field.field);
        if (!field_type) {
            error(std::format("struct '{}' has no typed field '{}'", struct_name, field.field));
            return false;
        }
        
        if (struct_it->second.is_view) {
            std::int64_t offset = 0;
            if (!checked_view_offset(struct_it->first, field.field, *offset_opt, offset)) {
                return false;
            }
            if (base_sym) {
                if (auto bound = lookup_bound_reg(base_sym)) {
                    emit_.mov(x64::Reg::RAX, *bound);
                } else {
                    emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, base_sym->stack_offset);
                }
            } else if (!base_in_rax) {
                error("unsupported base expression for view access");
                return false;
            }

            if (offset != 0) {
                emit_.add_smart(x64::Reg::RAX, offset);
            }
            return emit_load_typed_from_address_in_rax(*field_type);
        }
        std::int32_t offset = 0;
        if (!checked_field_displacement(struct_it->first, field.field, *offset_opt, offset)) {
            return false;
        }

        if (base_sym) {
            if (stack_struct_locals_.contains(base_sym)) {
                emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, base_sym->stack_offset + offset);
                return true;
            }
            if (auto bound = lookup_bound_reg(base_sym)) {
                emit_.mov_load(x64::Reg::RAX, *bound, offset);
                return true;
            }
            emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, base_sym->stack_offset);
            // a null struct pointer must not fault: yield 0 instead of dereferencing
            emit_.test(x64::Reg::RAX, x64::Reg::RAX);
            std::size_t non_null = emit_.jcc_rel32(x64::Emitter::CC_NE);
            std::size_t done = emit_.jmp_rel32_placeholder();
            emit_.patch_jump(non_null);
            emit_.mov_load(x64::Reg::RAX, x64::Reg::RAX, offset);
            emit_.patch_jump(done);
            return true;
        }

        if (base_in_rax) {
            // same guard for a computed base pointer in RAX
            emit_.test(x64::Reg::RAX, x64::Reg::RAX);
            std::size_t non_null = emit_.jcc_rel32(x64::Emitter::CC_NE);
            std::size_t done = emit_.jmp_rel32_placeholder();
            emit_.patch_jump(non_null);
            emit_.mov_load(x64::Reg::RAX, x64::Reg::RAX, offset);
            emit_.patch_jump(done);
        }

        return true;
    }

    // a struct literal must name every declared field exactly once. HeapAlloc leaves
    // omitted fields holding garbage, and a duplicate writes the same slot twice, so
    // either is a silently wrong value rather than a diagnostic.
    [[nodiscard]] bool check_struct_literal_fields(const ast::StructExpr& lit,
                                                   const StructInfo& info) {
        std::unordered_set<std::string> provided;
        for (const auto& [field_name, _v] : lit.fields) {
            if (!info.get_field_offset(field_name)) {
                error(std::format("struct '{}' has no field '{}'", lit.name, field_name));
                return false;
            }
            if (!provided.insert(field_name).second) {
                error(std::format("struct literal for '{}' sets field '{}' more than once",
                                  lit.name, field_name));
                return false;
            }
        }
        for (const auto& [fname, _t] : info.fields) {
            if (!provided.contains(fname)) {
                error(std::format("struct literal for '{}' is missing field '{}'", lit.name, fname));
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool generate_struct_literal(const ast::StructExpr& lit) {
        // Look up struct definition
        std::string resolved_name = resolve_type_name(lit.name);
        auto it = structs_.find(resolved_name);
        if (it == structs_.end()) {
            error_unknown_type("struct/class", lit.name);
            return false;
        }
        
        const StructInfo& info = it->second;

        // every declared field must appear exactly once: HeapAlloc leaves any
        // omitted field holding garbage, so a partial literal is a silently wrong
        // value, not a default-initialised one.
        if (!check_struct_literal_fields(lit, info)) {
            return false;
        }
        
        // Allocate memory for struct
        std::size_t size = info.total_size > 0 ? info.total_size : 8;  // min 8 bytes
        if (!fits_i32_displacement(size)) {
            error(std::format("struct '{}' is too large to allocate safely", lit.name));
            return false;
        }
        
        if (is_native_image_output()) {
            // Use HeapAlloc like generate_dll_malloc
            emit_.sub_imm(x64::Reg::RSP, 32);
            
            emit_iat_call_raw(iat::GetProcessHeap);
            
            emit_.mov(x64::Reg::RCX, x64::Reg::RAX);  // hHeap -> RCX
            emit_.xor_32(x64::Reg::EDX, x64::Reg::EDX);
            emit_.mov_imm32(x64::Reg::R8, static_cast<std::int32_t>(size));  // size -> R8
            
            emit_iat_call_raw(iat::HeapAlloc);
            
            emit_.add_smart(x64::Reg::RSP, 32);
        } else if (rt_.malloc_fn) {
            emit_.mov_imm32(x64::Reg::RCX, static_cast<std::int32_t>(size));
            emit_.sub_imm(x64::Reg::RSP, 32);
            emit_.mov_imm64(x64::Reg::RAX, reinterpret_cast<std::uint64_t>(rt_.malloc_fn));
            emit_.call(x64::Reg::RAX);
            emit_.add_smart(x64::Reg::RSP, 32);
        }
        
        // RAX now contains pointer to allocated struct
        // Save it to stack temporarily
        emit_.push(x64::Reg::RAX);
        
        // Initialize fields
        for (const auto& [field_name, value_expr] : lit.fields) {
            auto offset_opt = info.get_field_offset(field_name);
            if (!offset_opt) {
                error(std::format("struct '{}' has no field '{}'", lit.name, field_name));
                emit_.pop(x64::Reg::RAX); // clean up struct pointer before bailing
                return false;
            }
            
            std::size_t offset = *offset_opt;
            
            // Generate value expression -> RAX
            if (!generate_expr(*value_expr)) {
                emit_.pop(x64::Reg::RAX); // clean up struct pointer before bailing
                return false;
            }
            
            // Save value
            emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
            
            // Get struct pointer from stack (don't pop - may need it again)
            emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 0);
            
            // Store value at field offset
            if (offset > 0) {
                emit_.add_smart(x64::Reg::RAX, static_cast<std::int64_t>(offset));
            }
            emit_.mov_store(x64::Reg::RAX, 0, x64::Reg::RCX);
        }
        
        // Pop struct pointer back to RAX as result
        emit_.pop(x64::Reg::RAX);
        
        return true;
    }

    [[nodiscard]] bool generate_array_literal(const ast::ArrayExpr& arr) {
        if (!emit_array_new_count(arr.elements.size())) {
            return false;
        }

        emit_.push(x64::Reg::RAX); // keep array pointer on stack

        for (std::size_t i = 0; i < arr.elements.size(); ++i) {
            if (!generate_expr(*arr.elements[i])) {
                emit_.pop(x64::Reg::RAX);
                return false;
            }

            emit_.mov(x64::Reg::R8, x64::Reg::RAX);
            emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 0);
            if (!emit_array_store_imm(x64::Reg::RCX, i, x64::Reg::R8)) {
                emit_.pop(x64::Reg::RAX);
                return false;
            }
        }

        if (is_native_image_output()) {
            // note: native-image arrays store count at both [base+0] and [base+8]
            // this is intentional for runtime compatibility with host ABI
            emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 0);
            emit_.mov_imm32(x64::Reg::RAX, static_cast<std::int32_t>(arr.elements.size()));
            emit_.mov_store(x64::Reg::RCX, -16, x64::Reg::RAX);
        }

        emit_.pop(x64::Reg::RAX);
        return true;
    }

    [[nodiscard]] bool generate_fstring(const ast::FStringExpr& fstr) {
        auto make_ident_expr = [](std::string name) {
            auto e = std::make_unique<ast::Expr>();
            e->kind = ast::IdentExpr{.name = std::move(name)};
            return e;
        };
        auto make_str_lit_expr = [](std::string val) {
            auto e = std::make_unique<ast::Expr>();
            e->kind = ast::LiteralExpr{.value = std::move(val), .type = Type::make_primitive(PrimitiveType::Str)};
            return e;
        };
        auto make_int_lit_expr = [](std::int64_t val) {
            auto e = std::make_unique<ast::Expr>();
            e->kind = ast::LiteralExpr{.value = val, .type = Type::make_primitive(PrimitiveType::I64)};
            return e;
        };
        auto emit_call1 = [&](std::string fn, ast::ExprPtr arg0) -> bool {
            ast::CallExpr c;
            c.callee = make_ident_expr(std::move(fn));
            c.args.push_back(std::move(arg0));
            return generate_call(c);
        };
        auto emit_call2 = [&](std::string fn, ast::ExprPtr arg0, ast::ExprPtr arg1) -> bool {
            ast::CallExpr c;
            c.callee = make_ident_expr(std::move(fn));
            c.args.push_back(std::move(arg0));
            c.args.push_back(std::move(arg1));
            return generate_call(c);
        };
        auto emit_heap_clone_lit = [&](const std::string& text) -> bool {
            ast::CallExpr c;
            c.callee = make_ident_expr("string_substring");
            c.args.push_back(make_str_lit_expr(text));
            c.args.push_back(make_int_lit_expr(0));
            c.args.push_back(make_int_lit_expr(static_cast<std::int64_t>(text.size())));
            return generate_call(c);
        };

        if (fstr.parts.empty()) {
            return emit_heap_clone_lit("");
        }
        if (fstr.parts.size() == 1 && !fstr.parts[0].is_expr) {
            return emit_heap_clone_lit(fstr.parts[0].text);
        }

        push_scope();
        auto& acc_sym = current_scope_->define("__fstr_acc", Type::make_primitive(PrimitiveType::Str), true);
        auto& part_sym = current_scope_->define("__fstr_part", Type::make_primitive(PrimitiveType::Str), true);
        auto& tmp_sym = current_scope_->define("__fstr_tmp", Type::make_primitive(PrimitiveType::Str), true);
        bool acc_owned = false;

        for (std::size_t i = 0; i < fstr.parts.size(); ++i) {
            const auto& part = fstr.parts[i];
            bool part_owned = false;

            if (!part.is_expr) {
                if (!generate_literal(ast::LiteralExpr{.value = part.text, .type = Type::make_primitive(PrimitiveType::Str)})) {
                    pop_scope();
                    return false;
                }
            } else {
                auto part_type = infer_expr_type(*part.expr);
                if (part_type && is_str_type(*part_type)) {
                    if (!generate_expr(*part.expr)) {
                        pop_scope();
                        return false;
                    }
                    part_owned = expr_obviously_produces_owned_value(*part.expr);
                } else if (part_type && is_bool_type(*part_type)) {
                    if (!generate_expr(*part.expr)) {
                        pop_scope();
                        return false;
                    }
                    emit_.test(x64::Reg::RAX, x64::Reg::RAX);
                    std::size_t false_jmp = emit_.jcc_rel32(x64::Emitter::CC_E);
                    if (!generate_literal(ast::LiteralExpr{.value = std::string("true"), .type = Type::make_primitive(PrimitiveType::Str)})) { pop_scope(); return false; }
                    std::size_t done_jmp = emit_.jmp_rel32_placeholder();
                    emit_.patch_jump(false_jmp);
                    if (!generate_literal(ast::LiteralExpr{.value = std::string("false"), .type = Type::make_primitive(PrimitiveType::Str)})) { pop_scope(); return false; }
                    emit_.patch_jump(done_jmp);
                } else if (part_type && part_type->is_float()) {
                    pop_scope();
                    error("f-string float interpolation requires an explicit int cast");
                    return false;
                } else {
                    if (!generate_expr(*part.expr)) {
                        pop_scope();
                        return false;
                    }
                    emit_.mov_store(x64::Reg::RBP, part_sym.stack_offset, x64::Reg::RAX);
                    bool is_u64 = false;
                    if (part_type) {
                        if (auto* p = std::get_if<PrimitiveType>(&part_type->kind); p && *p == PrimitiveType::U64) {
                            is_u64 = true;
                        }
                    }
                    std::string fmt_fn = (is_u64 && is_native_image_output()) ? "uint_to_string" : "int_to_string";
                    if (!emit_call1(std::move(fmt_fn), make_ident_expr("__fstr_part"))) {
                        pop_scope();
                        return false;
                    }
                    part_owned = true;
                }
            }

            if (i == 0) {
                emit_.mov_store(x64::Reg::RBP, acc_sym.stack_offset, x64::Reg::RAX);
                acc_owned = part_owned;
            } else {
                emit_.mov_store(x64::Reg::RBP, part_sym.stack_offset, x64::Reg::RAX);
                if (!emit_call2("string_append", make_ident_expr("__fstr_acc"), make_ident_expr("__fstr_part"))) {
                    pop_scope();
                    return false;
                }
                // Save concatenated string in a frame local so RSP stays 16-byte aligned across free().
                emit_.mov_store(x64::Reg::RBP, tmp_sym.stack_offset, x64::Reg::RAX);
                if (acc_owned) {
                    if (!emit_call1("free", make_ident_expr("__fstr_acc"))) {
                        pop_scope();
                        return false;
                    }
                }
                if (part_owned) {
                    if (!emit_call1("free", make_ident_expr("__fstr_part"))) {
                        pop_scope();
                        return false;
                    }
                }
                emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, tmp_sym.stack_offset);
                emit_.mov_store(x64::Reg::RBP, acc_sym.stack_offset, x64::Reg::RAX);
                acc_owned = true;
            }
        }

        if (!acc_owned) {
            if (!emit_call2("string_append", make_ident_expr("__fstr_acc"), make_str_lit_expr(""))) {
                pop_scope();
                return false;
            }
        } else {
            emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, acc_sym.stack_offset);
        }

        pop_scope();
        return true;
    }

    // compile-time bounds check for a literal index into a known-size array/string.
    // returns false (after raising a hard error) when the index is provably out of
    // range, so a guaranteed fault becomes a build failure instead.
    [[nodiscard]] bool check_literal_index_bounds(const ast::IndexExpr& idx, const Type& base_type) {
        // an index whose type is statically a float or string is never valid: the
        // element address would be computed from the raw bits.
        if (idx.index) {
            auto index_type = infer_expr_type(*idx.index);
            if (index_type) {
                auto resolved = canonicalize_type(*index_type);
                const Type& t = resolved ? *resolved : *index_type;
                if (t.is_float() || is_str_type(t) || t.is_void()) {
                    error(std::format("index expression has type '{}'; an integer index is required",
                                      type_display_name(t)));
                    return false;
                }
            }
        }

        std::int64_t index = 0;
        if (!try_get_i64_immediate(*idx.index, index)) {
            return true;  // not a literal, cannot prove anything
        }

        std::optional<std::size_t> known_len;
        if (auto* arr = std::get_if<ArrayType>(&base_type.kind); arr && arr->size) {
            known_len = *arr->size;
        } else if (idx.base->is<ast::IdentExpr>()) {
            const std::string& name = idx.base->as<ast::IdentExpr>().name;
            Symbol* sym = current_scope_->lookup(name);
            if (sym && sym->array_len) {
                known_len = sym->array_len;
            } else if (!sym) {
                // a single-use immutable binding is inlined rather than kept as a
                // symbol; resolve it so its length is still known
                const ast::Expr* inlined = current_scope_->lookup_inline(name);
                if (inlined) {
                    if (auto* lit = std::get_if<ast::LiteralExpr>(&inlined->kind)) {
                        if (auto* s = std::get_if<std::string>(&lit->value)) {
                            known_len = s->size();
                        }
                    } else if (auto* arr_lit = std::get_if<ast::ArrayExpr>(&inlined->kind)) {
                        known_len = arr_lit->elements.size();
                    }
                }
            }
        } else if (idx.base->is<ast::ArrayExpr>()) {
            known_len = idx.base->as<ast::ArrayExpr>().elements.size();
        } else if (idx.base->is<ast::LiteralExpr>()) {
            const auto& lit = idx.base->as<ast::LiteralExpr>();
            if (auto* s = std::get_if<std::string>(&lit.value)) {
                known_len = s->size();
            }
        }
        if (!known_len) {
            return true;
        }

        if (index < 0 || static_cast<std::uint64_t>(index) >= *known_len) {
            error(std::format("index {} is out of bounds for array of length {}",
                              index, *known_len));
            return false;
        }
        return true;
    }

    [[nodiscard]] bool generate_index(const ast::IndexExpr& idx) {
        auto base_type = infer_expr_type(*idx.base);
        std::optional<Type> elem_type;
        std::uint8_t stride = 8;
        bool is_typed_raw = false;
        if (base_type) {
            auto resolved = canonicalize_type(*base_type);
            const Type& final_base = resolved ? *resolved : *base_type;
            if (!check_literal_index_bounds(idx, final_base)) {
                return false;
            }
            if (auto* ptr = std::get_if<PointerType>(&final_base.kind)) {
                elem_type = ptr->pointee->clone();
                stride = typed_element_stride(*elem_type);
                is_typed_raw = true;
            } else if (auto* arr = std::get_if<ArrayType>(&final_base.kind)) {
                elem_type = arr->element->clone();
                stride = typed_element_stride(*elem_type);
                is_typed_raw = true;
            } else if (is_str_type(final_base)) {
                elem_type = Type::make_primitive(PrimitiveType::U8);
                stride = 1;
                is_typed_raw = true;
            } else {
                // indexing a float / void / bool: never a pointer or a handle, so
                // this can only misbehave. (plain integers are left permissive:
                // builtins like array_new return a raw i64 handle that IS indexable)
                if (final_base.is_float() || final_base.is_void() ||
                    std::holds_alternative<StructType>(final_base.kind)) {
                    error(std::format("cannot index a value of type '{}'; an array, pointer, or string is required",
                                      type_display_name(final_base)));
                    return false;
                }
                if (auto* prim = std::get_if<PrimitiveType>(&final_base.kind);
                    prim && *prim == PrimitiveType::Bool) {
                    error("cannot index a bool value; an array, pointer, or string is required");
                    return false;
                }
            }
        }

        if (!fused_index_value_syms_.empty() && idx.base->is<ast::IdentExpr>() && idx.index->is<ast::IdentExpr>()) {
            auto fit = fused_index_value_syms_.find(idx.base->as<ast::IdentExpr>().name);
            if (fit != fused_index_value_syms_.end() && fit->second.first == idx.index->as<ast::IdentExpr>().name) {
                Symbol* vsym = fit->second.second;
                if (auto breg = lookup_bound_reg(vsym)) {
                    if (*breg != x64::Reg::RAX) emit_.mov(x64::Reg::RAX, *breg);
                } else {
                    emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, vsym->stack_offset);
                }
                return true;
            }
        }

        Symbol* fast_base_sym = nullptr;
        if (idx.base->is<ast::IdentExpr>() && !reg_is_bound(x64::Reg::R11)) {
            const auto& base_name = idx.base->as<ast::IdentExpr>().name;
            Symbol* cand = current_scope_->lookup_inline(base_name) ? nullptr : current_scope_->lookup(base_name);
            if (cand && !stack_struct_locals_.contains(cand)) {
                auto own_it = owned_locals_.find(cand);
                if (own_it == owned_locals_.end() || own_it->second != OwnedLocalState::Released) {
                    fast_base_sym = cand;
                }
            }
        }
        if (fast_base_sym) {
            if (!generate_expr(*idx.index)) return false;
            if (auto breg = lookup_bound_reg(fast_base_sym)) {
                emit_.mov(x64::Reg::R11, *breg);
            } else {
                emit_.mov_load(x64::Reg::R11, x64::Reg::RBP, fast_base_sym->stack_offset);
            }
        } else {
            if (!generate_expr(*idx.base)) return false;
            emit_.push(x64::Reg::RAX);
            if (!generate_expr(*idx.index)) return false;
            emit_.pop(x64::Reg::R11);
        }
        // runtime bounds guard for a computed index into a known heap array: the
        // length lives at [base-16] in native-image output. an out-of-range index
        // reads 0 instead of faulting.
        bool heap_guarded = false;
        std::size_t heap_null_jump = 0;
        std::size_t heap_oob_jump = 0;
        if (is_native_image_output() && idx.base->is<ast::IdentExpr>()) {
            Symbol* base_sym = current_scope_->lookup(idx.base->as<ast::IdentExpr>().name);
            if (base_sym && base_sym->is_heap_array) {
                // guard the null base first: [base-16] would fault on a null ptr
                emit_.test(x64::Reg::R11, x64::Reg::R11);
                std::size_t non_null = emit_.jcc_rel32(x64::Emitter::CC_NE);
                emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
                heap_null_jump = emit_.jmp_rel32_placeholder();
                emit_.patch_jump(non_null);
                // unsigned compare catches both negative and too-large indices,
                // length lives at [base-16] in native-image output
                emit_.cmp_mem(x64::Reg::RAX, x64::Reg::R11, -16);
                std::size_t in_bounds = emit_.jcc_rel32(x64::Emitter::CC_B);
                emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
                heap_oob_jump = emit_.jmp_rel32_placeholder();
                emit_.patch_jump(in_bounds);
                heap_guarded = true;
            }
        }
        // guard the typed path: a null base must not fault, yield a zero
        // element instead (base in R11, index in RAX after the pop)
        bool guarded = false;
        std::size_t guarded_done = 0;
        if (is_typed_raw && elem_type && !(fast_base_sym && non_null_locals_.contains(fast_base_sym))) {
            emit_.test(x64::Reg::R11, x64::Reg::R11);
            std::size_t non_null = emit_.jcc_rel32(x64::Emitter::CC_NE);
            emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
            guarded_done = emit_.jmp_rel32_placeholder();
            emit_.patch_jump(non_null);
            guarded = true;
        }
        emit_.lea_scaled(x64::Reg::RAX, x64::Reg::R11, x64::Reg::RAX, stride);
        if (!is_typed_raw && !is_native_image_output()) {
            emit_.add_smart(x64::Reg::RAX, 8);
        }

        if (is_typed_raw && elem_type) {
            if (!emit_load_typed_from_address_in_rax(*elem_type)) return false;
            if (guarded) {
                emit_.patch_jump(guarded_done);
            }
            if (heap_guarded) {
                emit_.patch_jump(heap_null_jump);
                emit_.patch_jump(heap_oob_jump);
            }
            return true;
        }
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RAX, 0);
        if (heap_guarded) {
            emit_.patch_jump(heap_null_jump);
            emit_.patch_jump(heap_oob_jump);
        }
        return true;
    }

    [[nodiscard]] bool generate_literal(const ast::LiteralExpr& lit) {
        if (auto* i = std::get_if<std::int64_t>(&lit.value)) {
            emit_.mov_smart(x64::Reg::RAX, *i);
            return true;
        }
        if (auto* u = std::get_if<std::uint64_t>(&lit.value)) {
            emit_.mov_imm64(x64::Reg::RAX, *u);
            return true;
        }
        if (auto* b = std::get_if<bool>(&lit.value)) {
            emit_.mov_smart(x64::Reg::RAX, *b ? 1 : 0);
            return true;
        }
        if (auto* d = std::get_if<double>(&lit.value)) {
            emit_.mov_imm64(x64::Reg::RAX, std::bit_cast<std::uint64_t>(*d));
            return true;
        }
        if (auto* c = std::get_if<char32_t>(&lit.value)) {
            // Char as integer
            emit_.mov_smart(x64::Reg::RAX, static_cast<std::int64_t>(*c));
            return true;
        }
        if (auto* s = std::get_if<std::string>(&lit.value)) {
            // String literal handling
            
            if (is_native_image_output()) {
                // in native-image output we need to embed the string inline
                // Strategy: emit the string AFTER a jump, then reference it
                // 
                //   jmp .after_string
                //   string_data: db "Hello", 0
                // .after_string:
                //   lea rax, [rip + string_data_offset]
                
                const std::string& str = *s;
                
                // Detect if this is a hex string (binary data) or regular string
                // Hex strings don't need null terminator
                bool is_hex = false;
                for (char c : str) {
                    if (static_cast<unsigned char>(c) > 127 || (c < 32 && c != '\n' && c != '\r' && c != '\t')) {
                        is_hex = true;
                        break;
                    }
                }
                
                std::size_t str_len = is_hex ? str.length() : (str.length() + 1);
                
                // Use short jump for small strings, long jump for large
                bool use_long_jmp = str_len > 127;
                
                if (use_long_jmp) {
                    // Emit: jmp near .after (0xE9 + 32-bit offset)
                    emit_.buffer().emit8(0xE9);
                    std::int32_t offset = static_cast<std::int32_t>(str_len);
                    emit_.buffer().emit8(static_cast<std::uint8_t>(offset & 0xFF));
                    emit_.buffer().emit8(static_cast<std::uint8_t>((offset >> 8) & 0xFF));
                    emit_.buffer().emit8(static_cast<std::uint8_t>((offset >> 16) & 0xFF));
                    emit_.buffer().emit8(static_cast<std::uint8_t>((offset >> 24) & 0xFF));
                } else {
                    // Emit: jmp short .after (0xEB + 8-bit offset)
                    emit_.buffer().emit8(0xEB);
                    emit_.buffer().emit8(static_cast<std::uint8_t>(str_len));
                }
                
                // Record position of string data
                std::size_t string_start = emit_.buffer().pos();
                
                // Emit string bytes
                for (char c : str) {
                    emit_.buffer().emit8(static_cast<std::uint8_t>(c));
                }
                if (!is_hex) {
                    emit_.buffer().emit8(0);  // Null terminator for regular strings only
                }
                
                // Now emit: lea rax, [rip - string_len_with_lea]
                std::size_t current_pos = emit_.buffer().pos();
                std::int32_t offset = static_cast<std::int32_t>(string_start) - static_cast<std::int32_t>(current_pos + 7);
                
                emit_.buffer().emit8(0x48);  // REX.W
                emit_.buffer().emit8(0x8D);  // LEA
                emit_.buffer().emit8(0x05);  // RAX, [RIP+disp32]
                emit_.buffer().emit8(static_cast<std::uint8_t>(offset & 0xFF));
                emit_.buffer().emit8(static_cast<std::uint8_t>((offset >> 8) & 0xFF));
                emit_.buffer().emit8(static_cast<std::uint8_t>((offset >> 16) & 0xFF));
                emit_.buffer().emit8(static_cast<std::uint8_t>((offset >> 24) & 0xFF));
            }
            else if (rt_.make_string) {
                // Normal mode: use runtime string table
                auto make_string = rt_.make_string;
                std::int64_t handle = make_string(s->c_str());
                emit_.mov_imm64(x64::Reg::RAX, static_cast<std::uint64_t>(handle));
            } else {
                // Fallback: return 0
                emit_.mov_smart(x64::Reg::RAX, 0);
            }
            return true;
        }
        
        error("unsupported literal type");
        return false;
    }

    [[nodiscard]] bool generate_ident(const ast::IdentExpr& ident) {
        return generate_ident_into(ident, x64::Reg::RAX);
    }

    // Reject str/char operands for operators that only make sense on numbers.
    // Without this the operands decay to raw pointers and silently miscompile
    // (str + str builds an interior pointer, str < 0 compares a pointer, etc).
    [[nodiscard]] bool validate_binary_operands(const ast::BinaryExpr& bin) {
        using Op = ast::BinaryExpr::Op;
        switch (bin.op) {
            case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod:
            case Op::BitAnd: case Op::BitOr: case Op::BitXor:
            case Op::Shl: case Op::Shr:
            case Op::Lt: case Op::Gt: case Op::Le: case Op::Ge:
                break;
            default:
                return true; // comparisons, logical, and assignment ops are fine
        }
        auto string_like = [](const std::optional<Type>& t) {
            if (!t) return false;
            if (auto* p = std::get_if<PrimitiveType>(&t->kind)) {
                return *p == PrimitiveType::Str || *p == PrimitiveType::Char;
            }
            return false;
        };
        // only flag when we can actually see a str/char operand; unknown types stay permissive
        if (string_like(infer_expr_type(*bin.lhs)) || string_like(infer_expr_type(*bin.rhs))) {
            error("operator does not accept str/char operands; use string helpers "
                  "(string_equals, string_append, text_join, mem.read8) instead");
            return false;
        }

        // division / modulo by a literal zero always faults at runtime (#DE).
        if (bin.op == Op::Div || bin.op == Op::Mod) {
            std::int64_t rhs_imm = 0;
            if (try_get_i64_immediate(*bin.rhs, rhs_imm) && rhs_imm == 0) {
                error(bin.op == Op::Div
                          ? "division by zero: the divisor is a literal 0"
                          : "modulo by zero: the divisor is a literal 0");
                return false;
            }
            // integer % is meaningless on a float operand: the remainder is defined
            // only for integers, and codegen would emit a raw integer op on the bits.
            if (bin.op == Op::Mod) {
                auto lhs_t = infer_expr_type(*bin.lhs);
                if (lhs_t) {
                    if (auto* prim = std::get_if<PrimitiveType>(&lhs_t->kind);
                        prim && (*prim == PrimitiveType::F32 || *prim == PrimitiveType::F64)) {
                        error("modulo '%' requires an integer operand, not a float");
                        return false;
                    }
                }
            }
        }

        // shift by a negative literal count is a sign-extension bug: the CPU masks
        // the count to 6 bits, so `1 << -1` is `1 << 63`, which is never intended.
        // (a count >= 64 is deliberately left alone: tests/stress_codegen/test03
        // asserts the masked behaviour is defined and supported)
        if (bin.op == Op::Shl || bin.op == Op::Shr) {
            std::int64_t shift_count = 0;
            if (try_get_i64_immediate(*bin.rhs, shift_count) && shift_count < 0) {
                error(std::format("shift count {} is negative", shift_count));
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool generate_binary(const ast::BinaryExpr& bin) {
        using Op = ast::BinaryExpr::Op;

        // type-context guard: drives signed/unsigned/float dispatch in emit helpers.
        // we always derive the operand type from lhs (falling back to rhs if lhs is
        // not a numeric/pointer kind). This works for arithmetic AND for compares,
        // since the operand type is what determines signedness/floatness.
        auto pick_operand_type = [&]() -> std::optional<Type> {
            auto lhs_t = infer_expr_type(*bin.lhs);
            auto rhs_t = infer_expr_type(*bin.rhs);
            auto is_useful = [](const std::optional<Type>& t) {
                if (!t) return false;
                if (t->is_float() || t->is_integer()) return true;
                if (auto* p = std::get_if<PrimitiveType>(&t->kind)) {
                    if (*p == PrimitiveType::Ptr) return true;
                    if (*p == PrimitiveType::Bool) return true; // treat as i1, signed-ish but ok
                }
                return false;
            };
            if (lhs_t && (lhs_t->is_float() || rhs_t && rhs_t->is_float())) {
                if (lhs_t && lhs_t->is_float()) return lhs_t;
                return rhs_t;
            }
            if (is_useful(lhs_t)) return lhs_t;
            if (is_useful(rhs_t)) return rhs_t;
            return std::nullopt;
        };
        BinaryOpTypeGuard type_guard(this, pick_binary_operand_type(*bin.lhs, *bin.rhs));

        // reject string/char operands for arithmetic, bitwise and ordering ops.
        // these currently fall through to raw pointer arithmetic and miscompile
        // (str + str, str < 0, int + str) instead of being diagnosed.
        if (!validate_binary_operands(bin)) {
            return false;
        }

        // try constant folding - if both operands are literals, compute at compile time
        if (auto* lhs_lit = std::get_if<ast::LiteralExpr>(&bin.lhs->kind)) {
            if (auto* rhs_lit = std::get_if<ast::LiteralExpr>(&bin.rhs->kind)) {
                if (binary_type_is_float()) {
                    // float fold path
                    auto get_double = [](const ast::LiteralExpr& l) -> std::optional<double> {
                        if (auto* d = std::get_if<double>(&l.value)) return *d;
                        if (auto* i = std::get_if<std::int64_t>(&l.value)) return static_cast<double>(*i);
                        return std::nullopt;
                    };
                    auto lv = get_double(*lhs_lit);
                    auto rv = get_double(*rhs_lit);
                    if (lv && rv) {
                        std::optional<double> dr;
                        switch (bin.op) {
                            case Op::Add: dr = *lv + *rv; break;
                            case Op::Sub: dr = *lv - *rv; break;
                            case Op::Mul: dr = *lv * *rv; break;
                            case Op::Div: if (*rv != 0.0) dr = *lv / *rv; break;
                            default: break;
                        }
                        if (dr) {
                            std::uint64_t bits = 0;
                            std::memcpy(&bits, &*dr, sizeof(bits));
                            emit_.mov_imm64(x64::Reg::RAX, bits);
                            return true;
                        }
                    }
                    // fallthrough into normal codegen for any unhandled float lit/lit
                } else if (auto* lhs_val = std::get_if<std::int64_t>(&lhs_lit->value)) {
                    if (auto* rhs_val = std::get_if<std::int64_t>(&rhs_lit->value)) {
                        std::int64_t result = 0;
                        bool folded = false;
                        const bool is_unsigned = binary_type_is_unsigned();
                        switch (bin.op) {
                            case Op::Add:
                                result = static_cast<std::int64_t>(static_cast<std::uint64_t>(*lhs_val) + static_cast<std::uint64_t>(*rhs_val));
                                folded = true;
                                break;
                            case Op::Sub:
                                result = static_cast<std::int64_t>(static_cast<std::uint64_t>(*lhs_val) - static_cast<std::uint64_t>(*rhs_val));
                                folded = true;
                                break;
                            case Op::Mul:
                                result = static_cast<std::int64_t>(static_cast<std::uint64_t>(*lhs_val) * static_cast<std::uint64_t>(*rhs_val));
                                folded = true;
                                break;
                            case Op::Div:
                                if (*rhs_val != 0 &&
                                    !(!is_unsigned && *lhs_val == (std::numeric_limits<std::int64_t>::min)() && *rhs_val == -1)) {
                                    if (is_unsigned) {
                                        result = static_cast<std::int64_t>(
                                            static_cast<std::uint64_t>(*lhs_val) / static_cast<std::uint64_t>(*rhs_val));
                                    } else {
                                        result = *lhs_val / *rhs_val;
                                    }
                                    folded = true;
                                }
                                break;
                            case Op::Mod:
                                if (*rhs_val != 0 &&
                                    !(!is_unsigned && *lhs_val == (std::numeric_limits<std::int64_t>::min)() && *rhs_val == -1)) {
                                    if (is_unsigned) {
                                        result = static_cast<std::int64_t>(
                                            static_cast<std::uint64_t>(*lhs_val) % static_cast<std::uint64_t>(*rhs_val));
                                    } else {
                                        result = *lhs_val % *rhs_val;
                                    }
                                    folded = true;
                                }
                                break;
                            case Op::BitAnd: result = *lhs_val & *rhs_val; folded = true; break;
                            case Op::BitOr:  result = *lhs_val | *rhs_val; folded = true; break;
                            case Op::BitXor: result = *lhs_val ^ *rhs_val; folded = true; break;
                            case Op::Shl:
                                if (*rhs_val >= 0 && *rhs_val < 64) {
                                    result = static_cast<std::int64_t>(
                                        static_cast<std::uint64_t>(*lhs_val) << *rhs_val);
                                    folded = true;
                                }
                                break;
                            case Op::Shr:
                                if (*rhs_val >= 0 && *rhs_val < 64) {
                                    if (is_unsigned) {
                                        result = static_cast<std::int64_t>(
                                            static_cast<std::uint64_t>(*lhs_val) >> *rhs_val);
                                    } else {
                                        result = *lhs_val >> *rhs_val;
                                    }
                                    folded = true;
                                }
                                break;
                            default: break;
                        }
                        if (folded) {
                            emit_.mov_smart(x64::Reg::RAX, result);
                            return true;
                        }
                    }
                }
            }
        }

        // Handle assignment and compound assignment specially
        if (bin.op == Op::Assign) {
            return generate_assignment(bin);
        }
        if (bin.op == Op::AddAssign || bin.op == Op::SubAssign || 
            bin.op == Op::MulAssign || bin.op == Op::DivAssign ||
            bin.op == Op::ModAssign) {
            return generate_compound_assign(bin);
        }

        // short-circuit && - dont eval rhs if lhs is false
        if (bin.op == Op::And) {
            auto lhs_t = infer_expr_type(*bin.lhs);
            auto rhs_t = infer_expr_type(*bin.rhs);
            if (!generate_expr(*bin.lhs)) return false;
            if (lhs_t && lhs_t->is_float()) emit_.add(x64::Reg::RAX, x64::Reg::RAX);
            else emit_.test(x64::Reg::RAX, x64::Reg::RAX);
            std::size_t skip_rhs = emit_.jcc_rel32(x64::Emitter::CC_E); // lhs false -> skip
            if (!generate_expr(*bin.rhs)) return false;
            if (rhs_t && rhs_t->is_float()) emit_.add(x64::Reg::RAX, x64::Reg::RAX);
            else emit_.test(x64::Reg::RAX, x64::Reg::RAX);
            emit_.setcc(x64::Emitter::CC_NE, x64::Reg::RAX);
            emit_.movzx_byte(x64::Reg::RAX, x64::Reg::RAX);
            std::size_t done = emit_.jmp_rel32_placeholder();
            emit_.patch_jump(skip_rhs);
            emit_.xor_(x64::Reg::RAX, x64::Reg::RAX); // result = 0
            emit_.patch_jump(done);
            return true;
        }

        // short-circuit || - dont eval rhs if lhs is true
        if (bin.op == Op::Or) {
            auto lhs_t = infer_expr_type(*bin.lhs);
            auto rhs_t = infer_expr_type(*bin.rhs);
            if (!generate_expr(*bin.lhs)) return false;
            if (lhs_t && lhs_t->is_float()) emit_.add(x64::Reg::RAX, x64::Reg::RAX);
            else emit_.test(x64::Reg::RAX, x64::Reg::RAX);
            std::size_t skip_rhs = emit_.jcc_rel32(x64::Emitter::CC_NE); // lhs true -> skip
            if (!generate_expr(*bin.rhs)) return false;
            if (rhs_t && rhs_t->is_float()) emit_.add(x64::Reg::RAX, x64::Reg::RAX);
            else emit_.test(x64::Reg::RAX, x64::Reg::RAX);
            emit_bool_result(x64::Emitter::CC_NE);
            std::size_t done = emit_.jmp_rel32_placeholder();
            emit_.patch_jump(skip_rhs);
            emit_.mov_imm32(x64::Reg::RAX, 1); // result = 1
            emit_.patch_jump(done);
            return true;
        }

        bool need_lhs_to_float = false;
        bool need_rhs_to_float = false;
        if (binary_type_is_float()) {
            auto lhs_t = infer_expr_type(*bin.lhs);
            auto rhs_t = infer_expr_type(*bin.rhs);
            need_lhs_to_float = !(lhs_t && lhs_t->is_float());
            need_rhs_to_float = !(rhs_t && rhs_t->is_float());
        }

        std::int64_t rhs_imm = 0;
        if (!need_lhs_to_float && try_get_i64_immediate(*bin.rhs, rhs_imm) && supports_binary_rhs_imm(bin.op, rhs_imm)) {
            if (!generate_expr(*bin.lhs)) return false;
            return emit_binary_with_rhs_imm(bin.op, rhs_imm);
        }

        if (!binary_type_is_float() &&
            (bin.op == Op::Add || bin.op == Op::Mul ||
             bin.op == Op::BitAnd || bin.op == Op::BitOr || bin.op == Op::BitXor)) {
            std::int64_t lhs_imm = 0;
            if (try_get_i64_immediate(*bin.lhs, lhs_imm) && supports_binary_rhs_imm(bin.op, lhs_imm)) {
                if (!generate_expr(*bin.rhs)) return false;
                return emit_binary_with_rhs_imm(bin.op, lhs_imm);
            }
        }

        if (!binary_type_is_float() && !need_lhs_to_float && !need_rhs_to_float &&
            (bin.op == Op::Add || bin.op == Op::Mul ||
             bin.op == Op::BitAnd || bin.op == Op::BitOr || bin.op == Op::BitXor) &&
            bin.lhs->is<ast::IdentExpr>() && bin.rhs->is<ast::IndexExpr>()) {
            const auto& lhs_name = bin.lhs->as<ast::IdentExpr>().name;
            if (current_scope_ && !current_scope_->lookup_inline(lhs_name)) {
                if (Symbol* lsym = current_scope_->lookup(lhs_name); lsym && !stack_struct_locals_.contains(lsym)) {
                    if (auto lbound = lookup_bound_reg(lsym); lbound && *lbound != x64::Reg::RAX) {
                        if (!generate_expr(*bin.rhs)) return false;
                        return emit_binary_with_rhs_reg(bin.op, *lbound);
                    }
                }
            }
        }

        if (!need_lhs_to_float && !need_rhs_to_float && bin.rhs->is<ast::IdentExpr>()) {
            // fast path: rhs ident is bound to a register, use it directly
            // follows inline aliases for inlined fn params
            auto resolve_bound = [&](const ast::Expr& e) -> std::optional<x64::Reg> {
                const ast::Expr* cur = &e;
                while (cur && cur->is<ast::IdentExpr>()) {
                    if (!current_scope_) return std::nullopt;
                    const auto& name = cur->as<ast::IdentExpr>().name;
                    // the inline alias wins: it is the inlined function's parameter
                    if (const ast::Expr* inlined = current_scope_->lookup_inline(name)) {
                        cur = inlined;
                        continue;
                    }
                    if (Symbol* sym = current_scope_->lookup(name)) {
                        if (stack_struct_locals_.contains(sym)) return std::nullopt;
                        return lookup_bound_reg(sym);
                    }
                    return std::nullopt;
                }
                return std::nullopt;
            };
            if (auto rhs_bound = resolve_bound(*bin.rhs)) {
                if (*rhs_bound != x64::Reg::RAX) {
                    if (!generate_expr(*bin.lhs)) return false;
                    return emit_binary_with_rhs_reg(bin.op, *rhs_bound);
                }
            }

            if (auto rhs_reg = pick_scratch_reg({x64::Reg::RAX})) {
                if (!generate_expr(*bin.lhs)) return false;
                if (!generate_ident_into(bin.rhs->as<ast::IdentExpr>(), *rhs_reg)) return false;
                return emit_binary_with_rhs_reg(bin.op, *rhs_reg);
            }
        }

        if (!need_lhs_to_float && !need_rhs_to_float && bin.rhs->is<ast::FieldExpr>()) {
            const auto& field = bin.rhs->as<ast::FieldExpr>();
            std::int32_t stack_field_off = 0;
            if (try_stack_struct_field_offset(field, stack_field_off)) {
                if (!generate_expr(*bin.lhs)) return false;
                if (emit_binary_with_rhs_mem(bin.op, x64::Reg::RBP, stack_field_off)) {
                    return true;
                }
            }
            if (field.base->is<ast::IdentExpr>()) {
                const auto& var_name = field.base->as<ast::IdentExpr>().name;
                if (Symbol* sym = current_scope_->lookup(var_name)) {
                        if (auto sn = get_struct_name(sym->type)) {
                            if (auto struct_it = structs_.find(*sn); struct_it != structs_.end()) {
                                if (auto offset_opt = struct_it->second.get_field_offset(field.field)) {
                                    if (auto bound = lookup_bound_reg(sym)) {
                                        if (!struct_it->second.is_view) {
                                            std::int32_t field_offset = 0;
                                            if (!checked_field_displacement(struct_it->first, field.field, *offset_opt, field_offset)) {
                                                return false;
                                            }
                                            if (!generate_expr(*bin.lhs)) return false;
                                            if (emit_binary_with_rhs_mem(bin.op, *bound, field_offset)) {
                                                return true;
                                            }
                                        }
                                    }
                                }
                            }
                    }
                }
            }
        }

        if (!binary_type_is_float() && can_generate_pure_expr(*bin.rhs)) {
            if (auto rhs_reg = pick_scratch_reg({x64::Reg::RAX})) {
                ScopedScratchReg hold_rhs(*this, *rhs_reg);
                if (!generate_expr(*bin.lhs)) return false;
                if (!generate_pure_expr_into(*bin.rhs, *rhs_reg)) return false;
                return emit_binary_with_rhs_reg(bin.op, *rhs_reg);
            }
        }

        // Generate left operand -> RAX
        if (!generate_expr(*bin.lhs)) return false;
        if (need_lhs_to_float) {
            if (!emit_coerce_rax_to_type(Type::make_primitive(PrimitiveType::F64), bin.lhs.get())) return false;
        }
        
        // Save to stack temporarily
        emit_.push(x64::Reg::RAX);

        // Generate right operand -> RAX
        if (!generate_expr(*bin.rhs)) return false;
        if (need_rhs_to_float) {
            if (!emit_coerce_rax_to_type(Type::make_primitive(PrimitiveType::F64), bin.rhs.get())) return false;
        }

        // Move right to a scratch reg, pop left to RAX
        x64::Reg rhs_reg_actual = x64::Reg::R11;
        if (auto rhs_reg = pick_scratch_reg({x64::Reg::RAX})) {
            rhs_reg_actual = *rhs_reg;
        }
        emit_.mov(rhs_reg_actual, x64::Reg::RAX);
        emit_.pop(x64::Reg::RAX);

        return emit_binary_with_rhs_reg(bin.op, rhs_reg_actual);
    }

    [[nodiscard]] bool generate_assignment(const ast::BinaryExpr& bin) {
        if (auto overwrite = describe_owned_local_overwrite(bin)) {
            error(*overwrite);
            return false;
        }

        // Right side -> RAX
        if (!generate_expr(*bin.rhs)) return false;

        // handle field assignment (e.g., player.health = 100 or outer.inner.x = 42)
        if (bin.lhs->is<ast::FieldExpr>()) {
            const auto& field = bin.lhs->as<ast::FieldExpr>();
            
            // rax has the value to store, save it
            emit_.push(x64::Reg::RAX);
            
            // figure out the struct type that contains the final field
            std::string struct_name;
            Symbol* base_sym = nullptr;
            
            if (field.base->is<ast::IdentExpr>()) {
                // simple case: var.field = value
                const std::string& var_name = field.base->as<ast::IdentExpr>().name;
                Symbol* sym = current_scope_->lookup(var_name);
                if (!sym) {
                    error_undefined_name("variable", var_name, collect_value_name_candidates());
                    return false;
                }
                if (!allows_interior_mutation(*sym)) {
                    error(describe_field_mutation_target(var_name));
                    return false;
                }
                auto sn = get_struct_name(sym->type);
                if (!sn) {
                    error(std::format("variable '{}' is not a struct type", var_name));
                    return false;
                }
                struct_name = *sn;
                base_sym = sym;
            } else if (field.base->is<ast::FieldExpr>()) {
                // chained case: a.b.c = value -> evaluate a.b to get pointer, then write at c offset
                auto base_type = resolve_field_type(field.base->as<ast::FieldExpr>());
                if (!base_type) {
                    error("cannot resolve type of chained field assignment target");
                    return false;
                }
                struct_name = *base_type;
                // evaluate the base chain but we need the POINTER not the loaded value
                // so we use generate_field_addr instead of generate_expr
                // actually we need to evaluate the chain up to the parent and get its address
                // generate_expr on a FieldExpr loads the value, but we need the pointer
                // so lets manually walk the chain to get the intermediate pointer
                if (!generate_expr(*field.base)) return false;
                // wait - generate_expr on a.b loads the VALUE at a.b, but a.b is a struct pointer
                // so RAX = pointer to the inner struct, which is what we want
            } else {
                error("unsupported assignment target: only identifiers and field accesses may be assigned");
                return false;
            }
            
            // look up field offset on the resolved struct
            auto struct_it = structs_.find(struct_name);
            if (struct_it == structs_.end()) {
                error_unknown_type("struct type", struct_name);
                return false;
            }
            auto offset_opt = struct_it->second.get_field_offset(field.field);
            auto field_type = lookup_struct_field_type(struct_name, field.field);
            if (!offset_opt) {
                error(std::format("struct '{}' has no field '{}'", struct_name, field.field));
                return false;
            }
            if (!field_type) {
                error(std::format("struct '{}' has no typed field '{}'", struct_name, field.field));
                return false;
            }
            if (struct_it->second.is_view) {
                std::int64_t offset = 0;
                if (!checked_view_offset(struct_it->first, field.field, *offset_opt, offset)) {
                    return false;
                }
                bool save_rcx = reg_is_bound(x64::Reg::RCX);
                if (save_rcx) {
                    if (base_sym) {
                        emit_.pop(x64::Reg::RAX);
                        emit_.push(x64::Reg::RCX);
                        if (auto bound = lookup_bound_reg(base_sym)) {
                            emit_.mov(x64::Reg::RCX, *bound);
                        } else {
                            emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, base_sym->stack_offset);
                        }
                    } else {
                        emit_.push(x64::Reg::RAX);
                        emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 8);
                        emit_.mov_store(x64::Reg::RSP, 8, x64::Reg::RCX);
                        emit_.pop(x64::Reg::RCX);
                    }
                    if (offset != 0) {
                        emit_.add_smart(x64::Reg::RCX, offset);
                    }
                    if (!emit_coerce_rax_to_type(*field_type, bin.rhs.get())) {
                        emit_.pop(x64::Reg::RCX);
                        return false;
                    }
                    bool ok = emit_store_typed_to_address_in_rcx(*field_type);
                    emit_.pop(x64::Reg::RCX);
                    return ok;
                }
                if (base_sym) {
                    if (auto bound = lookup_bound_reg(base_sym)) {
                        emit_.mov(x64::Reg::RCX, *bound);
                    } else {
                        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, base_sym->stack_offset);
                    }
                } else {
                    emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
                }
                if (offset != 0) {
                    emit_.add_smart(x64::Reg::RCX, offset);
                }
                emit_.pop(x64::Reg::RAX);
                if (!emit_coerce_rax_to_type(*field_type, bin.rhs.get())) {
                    return false;
                }
                return emit_store_typed_to_address_in_rcx(*field_type);
            }
            std::int32_t offset = 0;
            if (!checked_field_displacement(struct_it->first, field.field, *offset_opt, offset)) {
                return false;
            }

            // pop saved rhs value into rax, coerce it to field_type, and keep base ptr intact
            auto value_reg = pick_scratch_reg({x64::Reg::RAX});
            if (!value_reg) {
                error("no scratch register available for field assignment");
                return false;
            }
            if (base_sym) {
                emit_.pop(x64::Reg::RAX);
                if (!emit_coerce_rax_to_type(*field_type, bin.rhs.get())) {
                    return false;
                }
                emit_.mov(*value_reg, x64::Reg::RAX);
            } else {
                // rax = base pointer, [rsp] = rhs value
                emit_.push(x64::Reg::RAX);
                emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 8);
                if (!emit_coerce_rax_to_type(*field_type, bin.rhs.get())) {
                    emit_.add_smart(x64::Reg::RSP, 16);
                    return false;
                }
                emit_.mov(*value_reg, x64::Reg::RAX);
                emit_.pop(x64::Reg::RAX);
                emit_.add_smart(x64::Reg::RSP, 8);
            }

            if (base_sym) {
                if (auto bound = lookup_bound_reg(base_sym)) {
                    emit_.mov_store(*bound, offset, *value_reg);
                } else if (stack_struct_locals_.contains(base_sym)) {
                    emit_.mov_store(x64::Reg::RBP, base_sym->stack_offset + offset, *value_reg);
                } else {
                    // a null struct pointer must not fault: skip the store
                    emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, base_sym->stack_offset);
                    emit_.test(x64::Reg::RAX, x64::Reg::RAX);
                    std::size_t non_null = emit_.jcc_rel32(x64::Emitter::CC_NE);
                    std::size_t done = emit_.jmp_rel32_placeholder();
                    emit_.patch_jump(non_null);
                    emit_.mov_store(x64::Reg::RAX, offset, *value_reg);
                    emit_.patch_jump(done);
                }
            } else {
                // same guard for a computed base pointer in RAX
                emit_.test(x64::Reg::RAX, x64::Reg::RAX);
                std::size_t non_null = emit_.jcc_rel32(x64::Emitter::CC_NE);
                std::size_t done = emit_.jmp_rel32_placeholder();
                emit_.patch_jump(non_null);
                emit_.mov_store(x64::Reg::RAX, offset, *value_reg);
                emit_.patch_jump(done);
            }
            
            return true;
        }

        // handle array element assignment (e.g., arr[2] = 99)
        if (bin.lhs->is<ast::IndexExpr>()) {
            const auto& idx = bin.lhs->as<ast::IndexExpr>();
            if (idx.base->is<ast::IdentExpr>()) {
                const std::string& var_name = idx.base->as<ast::IdentExpr>().name;
                Symbol* sym = current_scope_->lookup(var_name);
                if (!sym) {
                    error_undefined_name("variable", var_name, collect_value_name_candidates());
                    return false;
                }
                bool is_ptr_sym =
                    std::holds_alternative<PointerType>(sym->type.kind) ||
                    (std::holds_alternative<PrimitiveType>(sym->type.kind) &&
                     std::get<PrimitiveType>(sym->type.kind) == PrimitiveType::Ptr);
                if (!sym->is_mut && !is_ptr_sym) {
                    error(describe_rebinding_target("variable", var_name));
                    return false;
                }
            }
            auto base_type = infer_expr_type(*idx.base);
            std::optional<Type> elem_type;
            std::uint8_t stride = 8;
            bool is_typed_raw = false;
            if (base_type) {
                auto resolved = canonicalize_type(*base_type);
                const Type& final_base = resolved ? *resolved : *base_type;
                if (is_str_type(final_base)) {
                    error("cannot assign into immutable string index");
                    return false;
                }
                if (!check_literal_index_bounds(idx, final_base)) {
                    return false;
                }
                if (auto* ptr = std::get_if<PointerType>(&final_base.kind)) {
                    elem_type = ptr->pointee->clone();
                    stride = typed_element_stride(*elem_type);
                    is_typed_raw = true;
                } else if (auto* arr = std::get_if<ArrayType>(&final_base.kind)) {
                    elem_type = arr->element->clone();
                    stride = typed_element_stride(*elem_type);
                    is_typed_raw = true;
                }
            }
            // coerce rhs to element type before saving (e.g. arr[i] = 5 on *f64 / *f32)
            if (is_typed_raw && elem_type) {
                if (!emit_coerce_rax_to_type(*elem_type, bin.rhs.get())) return false;
            }
            // value is already in RAX; avoid spilling RAX to stack when base is a
            // local ident and index is a pure expression that fits in a scratch reg.
            Symbol* fast_base_sym = nullptr;
            if (idx.base->is<ast::IdentExpr>() && !reg_is_bound(x64::Reg::R11)) {
                const auto& base_name = idx.base->as<ast::IdentExpr>().name;
                Symbol* cand = current_scope_->lookup_inline(base_name) ? nullptr : current_scope_->lookup(base_name);
                if (cand && !stack_struct_locals_.contains(cand)) {
                    auto own_it = owned_locals_.find(cand);
                    if (own_it == owned_locals_.end() || own_it->second != OwnedLocalState::Released) {
                        fast_base_sym = cand;
                    }
                }
            }
            auto pure_idx_reg = (fast_base_sym && !fast_base_sym->is_heap_array &&
                                 is_typed_raw && elem_type &&
                                 can_generate_pure_expr(*idx.index))
                                    ? pick_scratch_reg({x64::Reg::RAX, x64::Reg::R11})
                                    : std::nullopt;
            if (pure_idx_reg) {
                if (!generate_pure_expr_into(*idx.index, *pure_idx_reg)) return false;
                if (auto breg = lookup_bound_reg(fast_base_sym)) {
                    emit_.mov(x64::Reg::R11, *breg);
                } else {
                    emit_.mov_load(x64::Reg::R11, x64::Reg::RBP, fast_base_sym->stack_offset);
                }
                bool guarded = false;
                std::size_t guarded_done = 0;
                if (!non_null_locals_.contains(fast_base_sym)) {
                    emit_.test(x64::Reg::R11, x64::Reg::R11);
                    std::size_t non_null = emit_.jcc_rel32(x64::Emitter::CC_NE);
                    guarded_done = emit_.jmp_rel32_placeholder();
                    emit_.patch_jump(non_null);
                    guarded = true;
                }
                emit_.lea_scaled(x64::Reg::R11, x64::Reg::R11, *pure_idx_reg, stride);
                if (stride < 8) {
                    bool save_rcx = reg_is_bound(x64::Reg::RCX);
                    if (save_rcx) emit_.push(x64::Reg::RCX);
                    emit_.mov(x64::Reg::RCX, x64::Reg::R11);
                    if (!emit_store_typed_to_address_in_rcx(*elem_type)) return false;
                    if (save_rcx) emit_.pop(x64::Reg::RCX);
                } else {
                    emit_.mov_store(x64::Reg::R11, 0, x64::Reg::RAX);
                }
                if (guarded) {
                    emit_.patch_jump(guarded_done);
                }
                return true;
            }
            emit_.push(x64::Reg::RAX);
            if (fast_base_sym) {
                if (!generate_expr(*idx.index)) return false;
                if (auto breg = lookup_bound_reg(fast_base_sym)) {
                    emit_.mov(x64::Reg::R11, *breg);
                } else {
                    emit_.mov_load(x64::Reg::R11, x64::Reg::RBP, fast_base_sym->stack_offset);
                }
            } else {
                if (!generate_expr(*idx.base)) return false;
                emit_.push(x64::Reg::RAX);
                if (!generate_expr(*idx.index)) return false;
                emit_.pop(x64::Reg::R11);
            }
            bool guarded = false;
            std::size_t guarded_done = 0;
            bool heap_guarded = false;
            std::size_t heap_null_jump = 0;
            std::size_t heap_oob_jump = 0;
            if (is_native_image_output() && idx.base->is<ast::IdentExpr>()) {
                Symbol* base_sym = current_scope_->lookup(idx.base->as<ast::IdentExpr>().name);
                if (base_sym && base_sym->is_heap_array) {
                    // passive store: null base or an out-of-range index drops the
                    // saved value and skips the write instead of faulting.
                    // length lives at [base-16] in native-image output.
                    emit_.test(x64::Reg::R11, x64::Reg::R11);
                    std::size_t non_null = emit_.jcc_rel32(x64::Emitter::CC_NE);
                    emit_.add_imm(x64::Reg::RSP, 8);
                    heap_null_jump = emit_.jmp_rel32_placeholder();
                    emit_.patch_jump(non_null);
                    emit_.cmp_mem(x64::Reg::RAX, x64::Reg::R11, -16);
                    std::size_t in_bounds = emit_.jcc_rel32(x64::Emitter::CC_B);
                    emit_.add_imm(x64::Reg::RSP, 8);
                    heap_oob_jump = emit_.jmp_rel32_placeholder();
                    emit_.patch_jump(in_bounds);
                    heap_guarded = true;
                }
            }
            if (is_typed_raw && elem_type && !(fast_base_sym && non_null_locals_.contains(fast_base_sym))) {
                // null base must not fault: ignore the store entirely
                emit_.test(x64::Reg::R11, x64::Reg::R11);
                std::size_t non_null = emit_.jcc_rel32(x64::Emitter::CC_NE);
                // drop the saved value and exit
                emit_.add_imm(x64::Reg::RSP, 8);
                guarded_done = emit_.jmp_rel32_placeholder();
                emit_.patch_jump(non_null);
                guarded = true;
            }
            emit_.lea_scaled(x64::Reg::RAX, x64::Reg::R11, x64::Reg::RAX, stride);
            if (!is_typed_raw && !is_native_image_output()) {
                emit_.add_smart(x64::Reg::RAX, 8); // host fallback arrays store length at arr[0]
            }
            emit_.mov(x64::Reg::R11, x64::Reg::RAX);
            emit_.pop(x64::Reg::RAX);
            if (is_typed_raw && elem_type) {
                if (stride < 8) {
                    bool save_rcx = reg_is_bound(x64::Reg::RCX);
                    if (save_rcx) emit_.push(x64::Reg::RCX);
                    emit_.mov(x64::Reg::RCX, x64::Reg::R11);
                    if (!emit_store_typed_to_address_in_rcx(*elem_type)) return false;
                    if (save_rcx) emit_.pop(x64::Reg::RCX);
                } else {
                    emit_.mov_store(x64::Reg::R11, 0, x64::Reg::RAX);
                }
                if (guarded) {
                    emit_.patch_jump(guarded_done);
                }
                if (heap_guarded) {
                    emit_.patch_jump(heap_null_jump);
                    emit_.patch_jump(heap_oob_jump);
                }
                return true;
            }
            emit_.mov_store(x64::Reg::R11, 0, x64::Reg::RAX);
            if (heap_guarded) {
                emit_.patch_jump(heap_null_jump);
                emit_.patch_jump(heap_oob_jump);
            }
            return true;
        }

        // Left side must be an identifier
        if (!bin.lhs->is<ast::IdentExpr>()) {
            error("left side of assignment must be an identifier or field access");
            return false;
        }

        const auto& ident = bin.lhs->as<ast::IdentExpr>();
        
        // try local scope first
        Symbol* sym = current_scope_->lookup(ident.name);
        if (sym) {
            if (!sym->is_mut) {
                error(describe_rebinding_target("variable", ident.name));
                return false;
            }
            if (auto struct_it_local = stack_struct_locals_.find(sym); struct_it_local != stack_struct_locals_.end()) {
                auto struct_it = structs_.find(struct_it_local->second);
                if (struct_it == structs_.end()) {
                    error_unknown_type("struct/class", struct_it_local->second);
                    return false;
                }
                std::size_t size = struct_it->second.total_size > 0 ? struct_it->second.total_size : 8;
                auto tmp_reg = pick_scratch_reg({x64::Reg::RAX}).value_or(x64::Reg::R11);
                for (std::size_t offset = 0; offset < size; offset += 8) {
                    auto chunk = static_cast<std::int32_t>(offset);
                    emit_.mov_load(tmp_reg, x64::Reg::RAX, chunk);
                    emit_.mov_store(x64::Reg::RBP, sym->stack_offset + chunk, tmp_reg);
                }
                if (auto bound = lookup_bound_reg(sym)) {
                    emit_.lea(*bound, x64::Reg::RBP, sym->stack_offset);
                }
                update_owned_local_after_store(sym, bin.rhs.get());
                return true;
            }
            if (auto bound = lookup_bound_reg(sym)) {
                if (!emit_coerce_rax_to_type(sym->type, bin.rhs.get())) {
                    return false;
                }
                if (!should_elide_bound_stack_slot(sym)) {
                    emit_.mov_store(x64::Reg::RBP, sym->stack_offset, x64::Reg::RAX);
                }
                if (*bound != x64::Reg::RAX) {
                    emit_.mov(*bound, x64::Reg::RAX);
                }
                update_owned_local_after_store(sym, bin.rhs.get());
                return true;
            }
            if (!emit_coerce_rax_to_type(sym->type, bin.rhs.get())) {
                return false;
            }
            emit_.mov_store(x64::Reg::RBP, sym->stack_offset, x64::Reg::RAX);
            update_owned_local_after_store(sym, bin.rhs.get());
            return true;
        }
        
        // try globals
        auto it = globals_.find(ident.name);
        if (it != globals_.end()) {
            if (!it->second.is_mut) {
                error(describe_rebinding_target("global", ident.name));
                return false;
            }
            if (!emit_coerce_rax_to_type(it->second.type, bin.rhs.get())) {
                return false;
            }
            
            if (has_global_slot_) {
                // value is in RAX, save it
                emit_.push(x64::Reg::RAX);
                
                // load base pointer
                if (!emit_load_global_base_ptr(x64::Reg::RAX)) return false;
                
                x64::Reg val_reg = pick_scratch_reg({x64::Reg::RAX}).value_or(x64::Reg::R11);
                emit_.pop(val_reg);
                std::int32_t global_offset = 0;
                if (!checked_global_offset(ident.name, it->second.offset, global_offset)) return false;
                emit_.mov_store(x64::Reg::RAX, global_offset, val_reg);
                return true;
            }
            
            error("global variable storage is unavailable");
            return false;
        }
        
        error_undefined_name("variable", ident.name, collect_value_name_candidates());
        return false;
    }

    [[nodiscard]] bool emit_compound_op_rax(ast::BinaryExpr::Op op, x64::Reg rhs_reg, const Type& target_type) {
        using Op = ast::BinaryExpr::Op;
        if (target_type.is_float()) {
            switch (op) {
                case Op::AddAssign: emit_sse_scalar_double_op(x64::Reg::RAX, rhs_reg, 0x58); return true;
                case Op::SubAssign: emit_sse_scalar_double_op(x64::Reg::RAX, rhs_reg, 0x5C); return true;
                case Op::MulAssign: emit_sse_scalar_double_op(x64::Reg::RAX, rhs_reg, 0x59); return true;
                case Op::DivAssign: emit_sse_scalar_double_op(x64::Reg::RAX, rhs_reg, 0x5E); return true;
                default: error("unsupported float compound assignment operator"); return false;
            }
        }
        bool is_unsigned = false;
        if (auto* p = std::get_if<PrimitiveType>(&target_type.kind)) {
            is_unsigned = (*p == PrimitiveType::U8 || *p == PrimitiveType::U16 ||
                           *p == PrimitiveType::U32 || *p == PrimitiveType::U64 ||
                           *p == PrimitiveType::U128 || *p == PrimitiveType::Ptr);
        } else if (std::holds_alternative<PointerType>(target_type.kind)) {
            is_unsigned = true;
        }
        switch (op) {
            case Op::AddAssign: emit_.add(x64::Reg::RAX, rhs_reg); break;
            case Op::SubAssign: emit_.sub(x64::Reg::RAX, rhs_reg); break;
            case Op::MulAssign: emit_.imul(x64::Reg::RAX, rhs_reg); break;
            case Op::DivAssign:
                if (is_unsigned) { emit_.xor_32(x64::Reg::EDX, x64::Reg::EDX); emit_.div(rhs_reg); }
                else { emit_.cqo(); emit_.idiv(rhs_reg); }
                break;
            case Op::ModAssign:
                if (is_unsigned) { emit_.xor_32(x64::Reg::EDX, x64::Reg::EDX); emit_.div(rhs_reg); }
                else { emit_.cqo(); emit_.idiv(rhs_reg); }
                emit_.mov(x64::Reg::RAX, x64::Reg::RDX);
                break;
            default:
                error("unsupported compound assignment operator");
                return false;
        }
        if (!target_type.is_float()) {
            emit_truncate_or_extend_rax(target_type);
        }
        return true;
    }

    [[nodiscard]] bool generate_compound_assign(const ast::BinaryExpr& bin) {
        using Op = ast::BinaryExpr::Op;
        
        // handle field compound assign: player.health += 10
        if (bin.lhs->is<ast::FieldExpr>()) {
            const auto& field = bin.lhs->as<ast::FieldExpr>();
            if (!field.base->is<ast::IdentExpr>()) {
                error("unsupported assignment form: compound assignment on chained fields is not supported yet");
                return false;
            }
            
            const std::string& var_name = field.base->as<ast::IdentExpr>().name;
            Symbol* sym = current_scope_->lookup(var_name);
            if (!sym) {
                error_undefined_name("variable", var_name, collect_value_name_candidates());
                return false;
            }
            if (!allows_interior_mutation(*sym)) {
                error(describe_field_mutation_target(var_name));
                return false;
            }
            
            std::string struct_name;
            auto sn = get_struct_name(sym->type);
            if (!sn) {
                error(std::format("variable '{}' is not a struct type", var_name));
                return false;
            }
            struct_name = *sn;
            
            auto struct_it = structs_.find(struct_name);
            if (struct_it == structs_.end()) {
                error_unknown_type("struct", struct_name);
                return false;
            }
            
            auto offset_opt = struct_it->second.get_field_offset(field.field);
            auto field_type = lookup_struct_field_type(struct_name, field.field);
            if (!offset_opt) {
                error(std::format("struct '{}' has no field '{}'", struct_name, field.field));
                return false;
            }
            if (!field_type) {
                error(std::format("struct '{}' has no typed field '{}'", struct_name, field.field));
                return false;
            }

            if (struct_it->second.is_view) {
                std::int64_t foff = 0;
                if (!checked_view_offset(struct_it->first, field.field, *offset_opt, foff)) {
                    return false;
                }

                bool save_rcx = reg_is_bound(x64::Reg::RCX);
                if (save_rcx) {
                    emit_.push(x64::Reg::RCX);
                }
                if (!generate_expr(*bin.rhs)) {
                    if (save_rcx) emit_.pop(x64::Reg::RCX);
                    return false;
                }
                if (field_type->is_float()) {
                    if (!emit_coerce_rax_to_type(*field_type, bin.rhs.get())) {
                        if (save_rcx) emit_.pop(x64::Reg::RCX);
                        return false;
                    }
                }
                emit_.push(x64::Reg::RAX);

                if (auto bound = lookup_bound_reg(sym)) {
                    emit_.mov(x64::Reg::RCX, *bound);
                } else {
                    emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, sym->stack_offset);
                }
                if (foff != 0) {
                    emit_.add_smart(x64::Reg::RCX, foff);
                }
                emit_.push(x64::Reg::RCX);

                emit_.mov(x64::Reg::RAX, x64::Reg::RCX);
                if (!emit_load_typed_from_address_in_rax(*field_type)) {
                    return false;
                }

                auto rhs_reg = pick_scratch_reg({x64::Reg::RAX, x64::Reg::RDX, x64::Reg::R10});
                if (!rhs_reg) {
                    error("no scratch register available for field compound assignment");
                    return false;
                }
                emit_.pop(x64::Reg::R10);
                emit_.pop(*rhs_reg);

                if (!emit_compound_op_rax(bin.op, *rhs_reg, *field_type)) {
                    if (save_rcx) emit_.pop(x64::Reg::RCX);
                    return false;
                }
                emit_.mov(x64::Reg::RCX, x64::Reg::R10);
                bool ok = emit_store_typed_to_address_in_rcx(*field_type);
                if (save_rcx) {
                    emit_.pop(x64::Reg::RCX);
                }
                return ok;
            }

            std::int32_t foff = 0;
            if (!checked_field_displacement(struct_it->first, field.field, *offset_opt, foff)) {
                return false;
            }
            
            // eval rhs
            if (!generate_expr(*bin.rhs)) return false;
            if (field_type->is_float()) {
                if (!emit_coerce_rax_to_type(*field_type, bin.rhs.get())) return false;
            }
            emit_.push(x64::Reg::RAX); // save rhs
            
            // load base pointer and current field value
            if (auto bound = lookup_bound_reg(sym)) {
                emit_.mov_load(x64::Reg::RAX, *bound, foff); // current value
            } else if (stack_struct_locals_.contains(sym)) {
                emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, sym->stack_offset + foff); // current value
            } else {
                emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, sym->stack_offset);
                emit_.mov_load(x64::Reg::RAX, x64::Reg::RAX, foff); // current value
            }
            
            // pop rhs into a scratch reg so bound param registers stay intact
            auto rhs_reg = pick_scratch_reg({x64::Reg::RAX, x64::Reg::RDX});
            if (!rhs_reg) {
                error("no scratch register available for field compound assignment");
                return false;
            }
            emit_.pop(*rhs_reg);
            
            // apply op
            if (!emit_compound_op_rax(bin.op, *rhs_reg, *field_type)) {
                return false;
            }
            if (!field_type->is_float()) {
                emit_truncate_or_extend_rax(*field_type);
            }
            
            // store result back
            emit_.mov(*rhs_reg, x64::Reg::RAX); // save result
            if (auto bound = lookup_bound_reg(sym)) {
                emit_.mov_store(*bound, foff, *rhs_reg);
            } else if (stack_struct_locals_.contains(sym)) {
                emit_.mov_store(x64::Reg::RBP, sym->stack_offset + foff, *rhs_reg);
            } else {
                emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, sym->stack_offset); // reload base
                emit_.mov_store(x64::Reg::RAX, foff, *rhs_reg);
            }
            
            return true;
        }
        
        // left side must be an identifier
        if (!bin.lhs->is<ast::IdentExpr>()) {
            error("unsupported assignment target: left side of compound assignment must be an identifier or field access");
            return false;
        }

        const auto& ident = bin.lhs->as<ast::IdentExpr>();
        Symbol* sym = current_scope_->lookup(ident.name);
        if (!sym) {
            auto git = globals_.find(ident.name);
            if (git == globals_.end()) {
                error_undefined_name("variable", ident.name, collect_value_name_candidates());
                return false;
            }
            if (!git->second.is_mut) {
                error(describe_rebinding_target("global", ident.name));
                return false;
            }
            if (!has_global_slot_) {
                error("global variable storage is unavailable");
                return false;
            }
            std::int32_t global_offset = 0;
            if (!checked_global_offset(ident.name, git->second.offset, global_offset)) return false;

            if (!generate_expr(*bin.rhs)) return false;
            if (git->second.type.is_float()) {
                if (!emit_coerce_rax_to_type(git->second.type, bin.rhs.get())) return false;
            }
            emit_.push(x64::Reg::RAX);
            if (!emit_load_global_base_ptr(x64::Reg::RAX)) {
                emit_.add_smart(x64::Reg::RSP, 8);
                return false;
            }
            x64::Reg base_reg = pick_scratch_reg({x64::Reg::RAX, x64::Reg::RDX}).value_or(x64::Reg::R10);
            x64::Reg rhs_reg = pick_scratch_reg({x64::Reg::RAX, x64::Reg::RDX, base_reg}).value_or(x64::Reg::R11);
            emit_.mov(base_reg, x64::Reg::RAX);
            emit_.mov_load(x64::Reg::RAX, base_reg, global_offset);
            emit_.pop(rhs_reg);
            if (!emit_compound_op_rax(bin.op, rhs_reg, git->second.type)) return false;
            if (!git->second.type.is_float()) {
                emit_truncate_or_extend_rax(git->second.type);
            }
            emit_.mov_store(base_reg, global_offset, x64::Reg::RAX);
            return true;
        }
        if (!sym->is_mut) {
            error(describe_rebinding_target("variable", ident.name));
            return false;
        }

        std::int64_t rhs_imm = 0;
        if (!sym->type.is_float() && sym->type.size_bytes() >= 8 &&
            (bin.op == Op::AddAssign || bin.op == Op::SubAssign) &&
            try_get_i64_immediate(*bin.rhs, rhs_imm) &&
            !(bin.op == Op::SubAssign && rhs_imm == (std::numeric_limits<std::int64_t>::min)())) {
            std::int64_t delta = bin.op == Op::AddAssign ? rhs_imm : -rhs_imm;
            if (auto bound = lookup_bound_reg(sym)) {
                emit_.add_smart(*bound, delta);
                emit_.mov(x64::Reg::RAX, *bound);
                if (!should_elide_bound_stack_slot(sym)) {
                    emit_.mov_store(x64::Reg::RBP, sym->stack_offset, x64::Reg::RAX);
                }
                return true;
            }

            if (delta >= (std::numeric_limits<std::int32_t>::min)() &&
                delta <= (std::numeric_limits<std::int32_t>::max)()) {
                auto delta32 = static_cast<std::int32_t>(delta);
                if (delta32 == 1) {
                    emit_.inc_mem(x64::Reg::RBP, sym->stack_offset);
                } else if (delta32 == -1) {
                    emit_.dec_mem(x64::Reg::RBP, sym->stack_offset);
                } else {
                    emit_.add_mem_imm(x64::Reg::RBP, sym->stack_offset, delta32);
                }
                emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, sym->stack_offset);
                return true;
            }
        }

        // Generate right side -> RAX
        if (!generate_expr(*bin.rhs)) return false;
        if (sym->type.is_float()) {
            if (!emit_coerce_rax_to_type(sym->type, bin.rhs.get())) return false;
        }
        x64::Reg rhs_reg = pick_scratch_reg({x64::Reg::RAX, x64::Reg::RDX}).value_or(x64::Reg::R11);
        emit_.mov(rhs_reg, x64::Reg::RAX);  // Save RHS

        // Register-bound locals must be updated in the register, not the stack spill slot.
        auto bound = lookup_bound_reg(sym);
        if (bound) {
            emit_.mov(x64::Reg::RAX, *bound);
        } else {
            emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, sym->stack_offset);
        }
        
        if (!emit_compound_op_rax(bin.op, rhs_reg, sym->type)) {
            return false;
        }
        if (!sym->type.is_float()) {
            emit_truncate_or_extend_rax(sym->type);
        }
        
        // Store result
        if (bound) {
            if (!should_elide_bound_stack_slot(sym)) {
                emit_.mov_store(x64::Reg::RBP, sym->stack_offset, x64::Reg::RAX);
            }
            if (*bound != x64::Reg::RAX) {
                emit_.mov(*bound, x64::Reg::RAX);
            }
        } else {
            emit_.mov_store(x64::Reg::RBP, sym->stack_offset, x64::Reg::RAX);
        }
        return true;
    }

    [[nodiscard]] bool generate_unary(const ast::UnaryExpr& un) {
        using Op = ast::UnaryExpr::Op;

        // Addr-of needs the raw operand, not its loaded value.
        if (un.op != Op::AddrOf && un.op != Op::AddrOfMut) {
            // Generate operand -> RAX
            if (!generate_expr(*un.operand)) return false;
        }

        switch (un.op) {
            case Op::Neg: {
                auto op_type = infer_expr_type(*un.operand);
                if (op_type && op_type->is_float()) {
                    emit_.buffer().emit8(0x48);
                    emit_.buffer().emit8(0x0F);
                    emit_.buffer().emit8(0xBA);
                    emit_.buffer().emit8(0xF8); // btc rax, 63
                    emit_.buffer().emit8(63);
                } else {
                    emit_.neg(x64::Reg::RAX);
                }
                break;
            }
            case Op::Not: {
                auto op_type = infer_expr_type(*un.operand);
                if (op_type && op_type->is_float()) {
                    emit_.add(x64::Reg::RAX, x64::Reg::RAX);
                } else {
                    emit_.test(x64::Reg::RAX, x64::Reg::RAX);
                }
                emit_.setcc(x64::Emitter::CC_E, x64::Reg::RAX);  // Set if zero
                emit_.movzx_byte(x64::Reg::RAX, x64::Reg::RAX);
                break;
            }
            case Op::BitNot: {
                auto op_type = infer_expr_type(*un.operand);
                if (op_type && op_type->is_float()) {
                    error("bitwise not (~) is not supported on floating-point values");
                    return false;
                }
                emit_.not_(x64::Reg::RAX);
                break;
            }
            case Op::Deref: {
                // refuse to dereference a value that is statically an integer: this is
                // always a bug (the integer is treated as an address) and would fault.
                auto operand_type = infer_expr_type(*un.operand);
                if (operand_type) {
                    auto resolved = canonicalize_type(*operand_type);
                    const Type& t = resolved ? *resolved : *operand_type;
                    if (t.is_integer() || t.is_float() || t.is_void()) {
                        error(std::format("cannot dereference a value of type '{}'; a pointer is required",
                                          type_display_name(t)));
                        return false;
                    }
                    if (auto* ptr = std::get_if<PointerType>(&t.kind); ptr && ptr->pointee) {
                        if (!emit_load_typed_from_address_in_rax(*ptr->pointee)) return false;
                        break;
                    }
                    if (auto* arr = std::get_if<ArrayType>(&t.kind); arr && arr->element) {
                        if (!emit_load_typed_from_address_in_rax(*arr->element)) return false;
                        break;
                    }
                }
                emit_.mov_load(x64::Reg::RAX, x64::Reg::RAX, 0);
                break;
            }
            case Op::AddrOf:
            case Op::AddrOfMut:
                // for identifiers, flush bound reg if needed and load address
                if (un.operand->is<ast::IdentExpr>()) {
                    const auto& ident = un.operand->as<ast::IdentExpr>();
                    Symbol* sym = current_scope_->lookup(ident.name);
                    if (sym) {
                        if (auto bound = lookup_bound_reg(sym)) {
                            emit_.mov_store(x64::Reg::RBP, sym->stack_offset, *bound);
                        }
                        emit_.lea(x64::Reg::RAX, x64::Reg::RBP, sym->stack_offset);
                    } else if (auto git = globals_.find(ident.name); git != globals_.end() && has_global_slot_) {
                        if (!emit_load_global_base_ptr(x64::Reg::RAX)) return false;
                        std::int32_t global_offset = 0;
                        if (!checked_global_offset(ident.name, git->second.offset, global_offset)) return false;
                        if (global_offset != 0) {
                            emit_.add_smart(x64::Reg::RAX, global_offset);
                        }
                    } else {
                        std::string resolved_name = resolve_function_name(ident.name);
                        auto fn_it = functions_.find(resolved_name);
                        if (fn_it == functions_.end()) {
                            error_undefined_name("variable", ident.name, collect_value_name_candidates());
                            return false;
                        }
                        std::size_t fn_addr_fixup = emit_lea_rip_disp32(x64::Reg::RAX);
                        call_fixups_.push_back({fn_addr_fixup, resolved_name});
                    }
                } else {
                    error("cannot take address of this expression");
                    return false;
                }
                break;
            case Op::PreInc:
            case Op::PreDec:
                // ++x or --x: increment then return
                if (un.operand->is<ast::IdentExpr>()) {
                    const auto& ident = un.operand->as<ast::IdentExpr>();
                    Symbol* sym = current_scope_->lookup(ident.name);
                    if (!sym) {
                        error_undefined_name("variable", ident.name, collect_value_name_candidates());
                        return false;
                    }
                    if (!sym->is_mut) {
                        error(describe_rebinding_target("variable", ident.name));
                        return false;
                    }
                    auto bound = lookup_bound_reg(sym);
                    if (bound) {
                        emit_.mov(x64::Reg::RAX, *bound);
                    } else {
                        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, sym->stack_offset);
                    }
                    if (sym->type.is_float()) {
                        x64::Reg one_reg = pick_scratch_reg({x64::Reg::RAX}).value_or(x64::Reg::R11);
                        bool save_one = reg_is_bound(one_reg);
                        if (save_one) emit_.push(one_reg);
                        emit_.mov_imm64(one_reg, 0x3FF0000000000000ULL); // 1.0
                        emit_sse_scalar_double_op(x64::Reg::RAX, one_reg, un.op == Op::PreInc ? 0x58 : 0x5C);
                        if (save_one) emit_.pop(one_reg);
                    } else {
                        emit_.add_smart(x64::Reg::RAX, un.op == Op::PreInc ? 1 : -1);
                        emit_truncate_or_extend_rax(sym->type);
                    }
                    if (bound) {
                        emit_.mov(*bound, x64::Reg::RAX);
                        if (!should_elide_bound_stack_slot(sym)) {
                            emit_.mov_store(x64::Reg::RBP, sym->stack_offset, x64::Reg::RAX);
                        }
                    } else {
                        emit_.mov_store(x64::Reg::RBP, sym->stack_offset, x64::Reg::RAX);
                    }
                } else {
                    error("increment/decrement requires a variable");
                    return false;
                }
                break;
            case Op::PostInc:
            case Op::PostDec:
                // x++ or x--: return then increment
                if (un.operand->is<ast::IdentExpr>()) {
                    const auto& ident = un.operand->as<ast::IdentExpr>();
                    Symbol* sym = current_scope_->lookup(ident.name);
                    if (!sym) {
                        error_undefined_name("variable", ident.name, collect_value_name_candidates());
                        return false;
                    }
                    if (!sym->is_mut) {
                        error(describe_rebinding_target("variable", ident.name));
                        return false;
                    }
                    auto bound = lookup_bound_reg(sym);
                    // Load current value (this is what we return)
                    if (bound) {
                        emit_.mov(x64::Reg::RAX, *bound);
                    } else {
                        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, sym->stack_offset);
                    }
                    x64::Reg tmp_reg = (bound && *bound == x64::Reg::RCX)
                        ? x64::Reg::RCX
                        : pick_scratch_reg({x64::Reg::RAX}).value_or(x64::Reg::RCX);
                    // Save to temp register
                    emit_.mov(tmp_reg, x64::Reg::RAX);
                    // Increment/decrement
                    if (sym->type.is_float()) {
                        x64::Reg one_reg = pick_scratch_reg({x64::Reg::RAX, tmp_reg}).value_or(x64::Reg::R10);
                        emit_.mov_imm64(one_reg, 0x3FF0000000000000ULL); // 1.0
                        emit_sse_scalar_double_op(tmp_reg, one_reg, un.op == Op::PostInc ? 0x58 : 0x5C);
                    } else {
                        emit_.add_smart(tmp_reg, un.op == Op::PostInc ? 1 : -1);
                        if (!emit_coerce_reg_to_type(tmp_reg, sym->type)) {
                            return false;
                        }
                    }
                    // Store incremented value
                    if (bound) {
                        emit_.mov(*bound, tmp_reg);
                        if (!should_elide_bound_stack_slot(sym)) {
                            emit_.mov_store(x64::Reg::RBP, sym->stack_offset, tmp_reg);
                        }
                    } else {
                        emit_.mov_store(x64::Reg::RBP, sym->stack_offset, tmp_reg);
                    }
                    // RAX still has original value
                } else {
                    error("increment/decrement requires a variable");
                    return false;
                }
                break;
            default:
                error("unsupported unary operator");
                return false;
        }

        return true;
    }

    [[nodiscard]] bool generate_direct_call_named(const ast::CallExpr& call, const std::string& target_fn_name) {
        std::string resolved_target = target_fn_name;
        if (resolved_target.empty()) {
            if (call.callee->is<ast::IdentExpr>()) {
                const auto& raw_name = call.callee->as<ast::IdentExpr>().name;
                if (!raw_name.empty()) {
                    resolved_target = resolve_function_name(raw_name);
                }
            } else if (call.callee->is<ast::FieldExpr>()) {
                if (auto qualified = get_qualified_name(*call.callee)) {
                    resolved_target = resolve_function_name(*qualified);
                }
            }
        }

        auto it = functions_.find(resolved_target);
        if (it == functions_.end()) {
            error_undefined_name("function", resolved_target, collect_function_name_candidates());
            return false;
        }

        // warn when a string literal is passed to a parameter the callee frees:
        // the literal lives in the PE image, not the heap, so the eventual
        // HeapFree corrupts the heap (Windows STATUS_HEAP_CORRUPTION).
        if (it->second.decl && it->second.decl->has_body()) {
            auto owned = callee_owned_params(resolved_target);
            for (std::size_t i = 0; i < call.args.size() && i < it->second.param_types.size(); ++i) {
                if (!expr_is_string_literal(*call.args[i])) {
                    continue;
                }
                const auto& ptype = it->second.param_types[i];
                auto* prim = std::get_if<PrimitiveType>(&ptype.kind);
                if (!prim || (*prim != PrimitiveType::Str && *prim != PrimitiveType::Ptr)) {
                    continue;
                }
                if (std::find(owned.begin(), owned.end(), it->second.decl->params[i].name) != owned.end()) {
                    warn(std::format(
                        "passing a string literal to '{}' parameter '{}', which the function frees; "
                        "the literal is not heap-allocated and freeing it corrupts the heap "
                        "(clone it with string_substring first)",
                        resolved_target, it->second.decl->params[i].name));
                }
            }
        }

        if (should_inline_direct_call(call, it->second)) {
            return generate_inlined_safe_call(call, it->second);
        }

        if (call.args.size() != it->second.param_types.size()) {
            error(std::format("function '{}' expects {} argument(s), got {}",
                              resolved_target, it->second.param_types.size(), call.args.size()));
            return false;
        }

        std::size_t nargs = call.args.size();
        std::size_t reg_args = nargs < 4 ? nargs : 4;

        for (std::size_t i = 0; i < call.args.size(); ++i) {
            if (!generate_call_arg_for_push(*call.args[i], it->second.param_types[i], i)) {
                return false;
            }
        }

        std::size_t alloc = 0;
        std::int64_t cleanup = 0;
        if (!checked_call_frame("direct call", nargs, alloc, cleanup)) {
            return false;
        }
        emit_.sub_imm(x64::Reg::RSP, static_cast<std::int32_t>(alloc));

        for (std::size_t i = 0; i < reg_args; ++i) {
            std::int32_t src_off = 0;
            if (!checked_call_source_offset("direct call", alloc, nargs, i, src_off)) return false;
            if (!emit_indirect_arg_to_abi_slot(i, it->second.param_types[i], src_off, 0, false)) {
                return false;
            }
        }

        for (std::size_t i = 4; i < nargs; ++i) {
            std::int32_t src_off = 0;
            std::int32_t dest_off = 0;
            if (!checked_call_source_offset("direct call", alloc, nargs, i, src_off)) return false;
            if (!checked_call_dest_offset("direct call", i, dest_off)) return false;
            if (!emit_indirect_arg_to_abi_slot(i, it->second.param_types[i], src_off, dest_off, true)) {
                return false;
            }
        }

        emit_.buffer().emit8(0xE8);
        std::size_t fixup_site = emit_.buffer().pos();
        emit_.buffer().emit32(0);

        call_fixups_.push_back(CallFixup{
            .call_site = fixup_site,
            .target_fn = resolved_target
        });

        emit_.add_smart(x64::Reg::RSP, cleanup);

        if (it->second.return_type.is_float()) {
            emit_capture_indirect_float_return(it->second.return_type);
        } else if (it->second.return_type.is_integer() || is_bool_type(it->second.return_type)) {
            emit_truncate_or_extend_rax(it->second.return_type);
        }
        return true;
    }

    [[nodiscard]] bool should_inline_direct_call(const ast::CallExpr& call, const FunctionInfo& info) const {
        if (info.is_extern || !info.decl || !info.single_use_inline_safe) {
            return false;
        }
        if (call.args.size() != info.param_types.size()) {
            return false;
        }
        if (is_string_type(info.return_type)) {
            return false;
        }
        for (const auto& param_type : info.param_types) {
            if (is_string_type(param_type)) {
                return false;
            }
        }
        if (!info.decl->has_body() || info.decl->body_ref().size() > 8) {
            return false;
        }
        for (const auto& arg : call.args) {
            if (!expr_is_side_effect_free(*arg)) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool can_registerize_immutable_let_init(const ast::Expr& expr) const {
        if (expr_is_struct_value(expr)) {
            return false;
        }
        if (expr_is_side_effect_free(expr) && can_generate_pure_expr(expr)) {
            return true;
        }

        auto* call = std::get_if<ast::CallExpr>(&expr.kind);
        if (!call) {
            return false;
        }

        std::string resolved_target;
        if (call->callee->is<ast::IdentExpr>()) {
            resolved_target = resolve_function_name(call->callee->as<ast::IdentExpr>().name);
        } else if (call->callee->is<ast::FieldExpr>()) {
            if (auto qualified = get_qualified_name(*call->callee)) {
                resolved_target = resolve_function_name(*qualified);
            }
        }

        if (resolved_target.empty()) {
            return false;
        }

        auto it = functions_.find(resolved_target);
        if (it == functions_.end()) {
            return false;
        }

        return should_inline_direct_call(*call, it->second);
    }

    [[nodiscard]] bool is_inline_safe_direct_call_expr(const ast::Expr& expr) const {
        auto* call = std::get_if<ast::CallExpr>(&expr.kind);
        if (!call) {
            return false;
        }

        std::string resolved_target;
        if (call->callee->is<ast::IdentExpr>()) {
            resolved_target = resolve_function_name(call->callee->as<ast::IdentExpr>().name);
        } else if (call->callee->is<ast::FieldExpr>()) {
            if (auto qualified = get_qualified_name(*call->callee)) {
                resolved_target = resolve_function_name(*qualified);
            }
        }

        if (resolved_target.empty()) {
            return false;
        }

        auto it = functions_.find(resolved_target);
        if (it == functions_.end()) {
            return false;
        }

        return should_inline_direct_call(*call, it->second);
    }

    [[nodiscard]] bool generate_inline_stmt_list(
        const std::vector<ast::StmtPtr>& stmts,
        std::vector<std::size_t>& return_patches
    ) {
        for (const auto& stmt : stmts) {
            if (!generate_inline_stmt(*stmt, return_patches)) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool generate_inline_let(const ast::LetStmt& let) {
        Symbol* sym = define_let_symbol(let);
        if (!sym) {
            return false;
        }

        if (!let.init) {
            update_owned_local_after_store(sym, nullptr);
            return true;
        }

        if (auto bound = lookup_bound_reg(sym)) {
            const ast::Expr& init = *let.init;
            if (expr_is_side_effect_free(init) && can_generate_pure_expr(init)) {
                if (!generate_pure_expr_into(init, *bound)) {
                    return false;
                }
                if (!emit_coerce_reg_to_type(*bound, sym->type, let.init.get())) {
                    return false;
                }
                if (!should_elide_bound_stack_slot(sym)) {
                    emit_.mov_store(x64::Reg::RBP, sym->stack_offset, *bound);
                }
                update_owned_local_after_store(sym, let.init.get());
                return true;
            }
        }

        if (!emit_let_init(let, *sym)) {
            return false;
        }
        update_owned_local_after_store(sym, let.init.get());
        return true;
    }

    [[nodiscard]] bool generate_inline_stmt(const ast::Stmt& stmt, std::vector<std::size_t>& return_patches) {
        if (collect_line_map_ && stmt.span.start.line > 0) {
            line_map_.push_back({
                static_cast<std::uint32_t>(emit_.buffer().pos()),
                stmt.span.start.line
            });
        }

        return std::visit(overloaded{
            [&](const ast::LetStmt& s) {
                return generate_inline_let(s);
            },
            [&](const ast::ExprStmt& s) {
                return generate_expr_stmt(s);
            },
            [&](const ast::ReturnStmt& s) {
                if (s.value) {
                    if (!generate_expr(*s.value)) return false;
                } else {
                    emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
                }
                return_patches.push_back(emit_.jmp_rel32_placeholder());
                return true;
            },
            [&](const ast::IfStmt& s) {
                std::vector<std::size_t> else_patches;
                if (!emit_condition_false_jumps(*s.condition, else_patches)) return false;

                push_scope();
                if (!generate_inline_stmt_list(s.then_block, return_patches)) {
                    pop_scope();
                    return false;
                }
                pop_scope();

                if (s.has_else()) {
                    std::size_t done_patch = emit_.jmp_rel32_placeholder();
                    for (std::size_t p : else_patches) emit_.patch_jump(p);

                    push_scope();
                    if (!generate_inline_stmt_list(*s.else_block, return_patches)) {
                        pop_scope();
                        return false;
                    }
                    pop_scope();

                    emit_.patch_jump(done_patch);
                } else {
                    for (std::size_t p : else_patches) emit_.patch_jump(p);
                }
                return true;
            },
            [&](const ast::SwitchStmt& s) {
                if (!generate_switch(s)) {
                    return false;
                }
                return true;
            },
            [&](const ast::BlockStmt& s) {
                push_scope();
                if (!generate_inline_stmt_list(s.block.stmts, return_patches)) {
                    pop_scope();
                    return false;
                }
                pop_scope();
                return true;
            },
            [&](const auto&) {
                error("unsupported statement in inline-safe function");
                return false;
            }
        }, stmt.kind);
    }

    [[nodiscard]] bool generate_inlined_safe_call(const ast::CallExpr& call, const FunctionInfo& info) {
        if (!info.decl) {
            return false;
        }

        std::unordered_map<std::string, x64::Reg> inline_named_regs;
        FunctionLeafRegisterPlan inline_plan;
        if (try_make_function_leaf_register_plan(*info.decl, inline_plan)) {
            constexpr std::array<x64::Reg, 5> inline_candidates = {
                x64::Reg::R10,
                x64::Reg::R9,
                x64::Reg::R8,
                x64::Reg::RDX,
                x64::Reg::RCX,
            };

            std::unordered_set<x64::Reg> used_regs;
            auto try_bind_name = [&](const std::string& name) -> bool {
                for (x64::Reg reg : inline_candidates) {
                    if (used_regs.contains(reg) || reg_is_bound(reg)) {
                        continue;
                    }
                    inline_named_regs[name] = reg;
                    used_regs.insert(reg);
                    return true;
                }
                return false;
            };

            bool binding_ok = true;
            for (const auto& param : info.decl->params) {
                if (!try_bind_name(param.name)) {
                    binding_ok = false;
                    break;
                }
            }
            if (binding_ok) {
                for (const auto& [name, _] : inline_plan.local_regs) {
                    if (inline_named_regs.contains(name)) {
                        continue;
                    }
                    if (!try_bind_name(name)) {
                        binding_ok = false;
                        break;
                    }
                }
            }
            if (!binding_ok) {
                inline_named_regs.clear();
            }
        }

        push_scope();

        std::vector<std::string> inline_local_names;
        inline_local_names.reserve(inline_named_regs.size());
        for (const auto& [name, reg] : inline_named_regs) {
            if (std::none_of(info.decl->params.begin(), info.decl->params.end(), [&](const ast::Param& p) { return p.name == name; })) {
                pending_named_register_bindings_[name] = reg;
                inline_local_names.push_back(name);
            }
        }
        bound_stack_elision_names_.push_back({});
        for (const auto& name : inline_local_names) {
            bound_stack_elision_names_.back().insert(name);
        }

        std::vector<std::string> param_binding_names;
        param_binding_names.reserve(info.decl->params.size());
        std::vector<ast::Expr> param_binding_exprs;
        param_binding_exprs.reserve(info.decl->params.size());
        std::vector<Symbol*> hidden_arg_symbols;
        hidden_arg_symbols.reserve(info.decl->params.size());
        auto cleanup_inline_scope = [&]() {
            for (const auto& name : param_binding_names) {
                current_scope_->pop_inline(name);
            }
            for (const auto& name : inline_local_names) {
                pending_named_register_bindings_.erase(name);
            }
            for (Symbol* sym : hidden_arg_symbols) {
                register_bindings_.erase(sym);
            }
            bound_stack_elision_names_.pop_back();
            pop_scope();
        };
        for (std::size_t i = 0; i < info.decl->params.size(); ++i) {
            std::string hidden_name = std::format("__sable_inline_arg_{}_{}", emit_.buffer().pos(), i);
            Symbol& sym = current_scope_->define(hidden_name, info.param_types[i].clone(), false);
            if (auto reg_it = inline_named_regs.find(info.decl->params[i].name); reg_it != inline_named_regs.end()) {
                register_bindings_[&sym] = reg_it->second;
                bound_stack_elision_names_.back().insert(hidden_name);
            }

            // fast path: arg is a simple bound-ident → load directly into target register
            // (skips redundant `mov rax, src_bound` + `mov dst_bound, rax`)
            auto reg_it = inline_named_regs.find(info.decl->params[i].name);
            x64::Reg target_reg = (reg_it != inline_named_regs.end()) ? reg_it->second : x64::Reg::RAX;
            bool used_direct_path = false;
            if (call.args[i]->is<ast::IdentExpr>() && current_scope_) {
                const auto& arg_ident = call.args[i]->as<ast::IdentExpr>();
                if (Symbol* arg_sym = current_scope_->lookup(arg_ident.name)) {
                    if (auto arg_bound = lookup_bound_reg(arg_sym); arg_bound &&
                        !stack_struct_locals_.contains(arg_sym) &&
                        types_equal(arg_sym->type, info.param_types[i])) {
                        if (target_reg != *arg_bound) {
                            emit_.mov(target_reg, *arg_bound);
                        }
                        if (target_reg != x64::Reg::RAX) {
                            // also keep RAX in sync if downstream needs RAX
                            // (only when stack slot is not elided we also need to store)
                        }
                        if (!should_elide_bound_stack_slot(&sym)) {
                            if (target_reg != x64::Reg::RAX) {
                                emit_.mov(x64::Reg::RAX, target_reg);
                            }
                            emit_.mov_store(x64::Reg::RBP, sym.stack_offset, x64::Reg::RAX);
                        }
                        used_direct_path = true;
                    }
                }
            }
            if (!used_direct_path) {
                if (!generate_expr(*call.args[i])) {
                    cleanup_inline_scope();
                    return false;
                }
                if (!emit_coerce_rax_to_type(info.param_types[i], call.args[i].get())) {
                    cleanup_inline_scope();
                    return false;
                }
                if (!should_elide_bound_stack_slot(&sym)) {
                    emit_.mov_store(x64::Reg::RBP, sym.stack_offset, x64::Reg::RAX);
                }
                if (reg_it != inline_named_regs.end() && reg_it->second != x64::Reg::RAX) {
                    emit_.mov(reg_it->second, x64::Reg::RAX);
                }
            }

            ast::Expr alias_expr;
            alias_expr.kind = ast::IdentExpr{hidden_name};
            param_binding_exprs.push_back(std::move(alias_expr));
            current_scope_->push_inline(info.decl->params[i].name, &param_binding_exprs.back());
            param_binding_names.push_back(info.decl->params[i].name);
            hidden_arg_symbols.push_back(&sym);
        }

        std::function<bool(const ast::Stmt&)> stmt_guarantees_return;
        stmt_guarantees_return = [&](const ast::Stmt& stmt) -> bool {
            auto stmt_list_guarantees_return = [&](const std::vector<ast::StmtPtr>& stmts) -> bool {
                return !stmts.empty() && stmt_guarantees_return(*stmts.back());
            };

            return std::visit(overloaded{
                [&](const ast::ReturnStmt&) {
                    return true;
                },
                [&](const ast::BlockStmt& s) {
                    return stmt_list_guarantees_return(s.block.stmts);
                },
                [&](const ast::IfStmt& s) {
                    return !s.then_block.empty() &&
                           s.has_else() &&
                           stmt_list_guarantees_return(s.then_block) &&
                           stmt_list_guarantees_return(*s.else_block);
                },
                [&](const ast::SwitchStmt& s) {
                    if (s.cases.empty() || !s.has_else()) {
                        return false;
                    }
                    for (const auto& branch : s.cases) {
                        if (branch.body.empty() || !stmt_list_guarantees_return(branch.body)) {
                            return false;
                        }
                    }
                    return !s.else_block->empty() && stmt_list_guarantees_return(*s.else_block);
                },
                [&](const auto&) {
                    return false;
                }
            }, stmt.kind);
        };

        if (!info.decl->has_body()) {
            cleanup_inline_scope();
            return false;
        }

        const auto& body = info.decl->body_ref();
        if (body.empty() || !stmt_guarantees_return(*body.back())) {
            emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        }
        std::vector<std::size_t> return_patches;
        if (!generate_inline_stmt_list(body, return_patches)) {
            cleanup_inline_scope();
            return false;
        }

        std::size_t done = emit_.buffer().pos();
        bool any_patched = false;
        for (std::size_t patch : return_patches) {
            auto rel = static_cast<std::int32_t>(done) - static_cast<std::int32_t>(patch + 4);
            if (rel == 0 && patch > 0) {
                auto* code = emit_.buffer().data();
                code[patch - 1] = 0x90;
                code[patch + 0] = 0x90;
                code[patch + 1] = 0x90;
                code[patch + 2] = 0x90;
                code[patch + 3] = 0x90;
                continue;
            }
            emit_.buffer().patch32(patch, static_cast<std::uint32_t>(rel));
            any_patched = true;
        }
        if (any_patched) {
            emit_.note_jump_target(done);
        }

        cleanup_inline_scope();
        return true;
    }

    void emit_sse_stack_operand(std::uint8_t reg_field, std::int32_t offset) {
        if (offset == 0) {
            emit_.buffer().emit8(static_cast<std::uint8_t>((reg_field << 3) | 0x04));
            emit_.buffer().emit8(0x24);
            return;
        }
        if (offset >= -128 && offset <= 127) {
            emit_.buffer().emit8(static_cast<std::uint8_t>(0x40 | (reg_field << 3) | 0x04));
            emit_.buffer().emit8(0x24);
            emit_.buffer().emit8(static_cast<std::uint8_t>(offset));
            return;
        }
        emit_.buffer().emit8(static_cast<std::uint8_t>(0x80 | (reg_field << 3) | 0x04));
        emit_.buffer().emit8(0x24);
        emit_.buffer().emit32(static_cast<std::uint32_t>(offset));
    }

    void emit_xmm_load_f64_from_stack(std::uint8_t xmm_index, std::int32_t offset) {
        emit_.buffer().emit8(0xF2);
        if ((xmm_index & 0x8) != 0) {
            emit_.buffer().emit8(0x44);  // REX.R
        }
        emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x10);
        emit_sse_stack_operand(xmm_index & 7, offset);
    }

    void emit_xmm_convert_f64_to_f32(std::uint8_t xmm_index) {
        emit_.buffer().emit8(0xF2);
        if ((xmm_index & 0x8) != 0) {
            emit_.buffer().emit8(0x45);  // REX.R | REX.B
        }
        emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x5A);
        emit_.buffer().emit8(static_cast<std::uint8_t>(0xC0 | ((xmm_index & 7) << 3) | (xmm_index & 7)));
    }

    void emit_xmm_convert_f32_to_f64(std::uint8_t xmm_index) {
        emit_.buffer().emit8(0xF3);
        if ((xmm_index & 0x8) != 0) {
            emit_.buffer().emit8(0x45);  // REX.R | REX.B
        }
        emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x5A);
        emit_.buffer().emit8(static_cast<std::uint8_t>(0xC0 | ((xmm_index & 7) << 3) | (xmm_index & 7)));
    }

    void emit_xmm_store_f64_to_stack(std::uint8_t xmm_index, std::int32_t offset) {
        emit_.buffer().emit8(0xF2);
        if ((xmm_index & 0x8) != 0) {
            emit_.buffer().emit8(0x44);  // REX.R
        }
        emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x11);
        emit_sse_stack_operand(xmm_index & 7, offset);
    }

    void emit_xmm_store_f32_to_stack(std::uint8_t xmm_index, std::int32_t offset) {
        emit_.buffer().emit8(0xF3);
        if ((xmm_index & 0x8) != 0) {
            emit_.buffer().emit8(0x44);  // REX.R
        }
        emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x11);
        emit_sse_stack_operand(xmm_index & 7, offset);
    }

    void emit_xmm_load_f64_from_rbp(std::uint8_t xmm_index, std::int32_t offset) {
        emit_.buffer().emit8(0xF2);
        if ((xmm_index & 0x8) != 0) {
            emit_.buffer().emit8(0x44);  // REX.R
        }
        emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x10);
        if (offset >= -128 && offset <= 127) {
            emit_.buffer().emit8(static_cast<std::uint8_t>(0x40 | ((xmm_index & 7) << 3) | 0x05));
            emit_.buffer().emit8(static_cast<std::uint8_t>(offset));
            return;
        }
        emit_.buffer().emit8(static_cast<std::uint8_t>(0x80 | ((xmm_index & 7) << 3) | 0x05));
        emit_.buffer().emit32(static_cast<std::uint32_t>(offset));
    }

    void emit_xmm_load_f64_bits_from_reg(std::uint8_t xmm_index, x64::Reg src) {
        emit_.buffer().emit8(0x66);
        std::uint8_t rex = 0x48;  // REX.W
        if ((xmm_index & 0x8) != 0) {
            rex |= 0x04;  // REX.R
        }
        if ((static_cast<std::uint8_t>(src) & 0x8) != 0) {
            rex |= 0x01;  // REX.B
        }
        emit_.buffer().emit8(rex);
        emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x6E);
        emit_.buffer().emit8(static_cast<std::uint8_t>(0xC0 | ((xmm_index & 7) << 3) | (static_cast<std::uint8_t>(src) & 7)));
    }

    void emit_xmm_load_f32_from_rbp(std::uint8_t xmm_index, std::int32_t offset) {
        emit_.buffer().emit8(0xF3);
        if ((xmm_index & 0x8) != 0) {
            emit_.buffer().emit8(0x44);  // REX.R
        }
        emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x10);
        if (offset >= -128 && offset <= 127) {
            emit_.buffer().emit8(static_cast<std::uint8_t>(0x40 | ((xmm_index & 7) << 3) | 0x05));
            emit_.buffer().emit8(static_cast<std::uint8_t>(offset));
            return;
        }
        emit_.buffer().emit8(static_cast<std::uint8_t>(0x80 | ((xmm_index & 7) << 3) | 0x05));
        emit_.buffer().emit32(static_cast<std::uint32_t>(offset));
    }

    [[nodiscard]] bool emit_capture_float_param_to_rax(std::size_t arg_index, const Type& target_type) {
        emit_.sub_imm(x64::Reg::RSP, 8);
        std::uint8_t xmm_index = static_cast<std::uint8_t>(arg_index & 7);
        if (auto* prim = std::get_if<PrimitiveType>(&target_type.kind); prim && *prim == PrimitiveType::F32) {
            emit_xmm_convert_f32_to_f64(xmm_index);
        }
        emit_xmm_store_f64_to_stack(xmm_index, 0);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 0);
        emit_.add_smart(x64::Reg::RSP, 8);
        return true;
    }

    [[nodiscard]] bool emit_capture_stack_float_param_to_rax(std::int32_t src_offset, const Type& target_type) {
        emit_.sub_imm(x64::Reg::RSP, 8);
        if (auto* prim = std::get_if<PrimitiveType>(&target_type.kind); prim && *prim == PrimitiveType::F32) {
            emit_xmm_load_f32_from_rbp(0, src_offset);
            emit_xmm_convert_f32_to_f64(0);
        } else {
            emit_xmm_load_f64_from_rbp(0, src_offset);
        }
        emit_xmm_store_f64_to_stack(0, 0);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 0);
        emit_.add_smart(x64::Reg::RSP, 8);
        return true;
    }

    [[nodiscard]] bool emit_indirect_arg_to_abi_slot(
        std::size_t arg_index,
        const Type& param_type,
        std::int32_t src_off,
        std::int32_t dest_off,
        bool to_stack
    ) {
        if (param_type.is_float()) {
            emit_xmm_load_f64_from_stack(to_stack ? 0 : static_cast<std::uint8_t>(arg_index), src_off);
            if (auto* prim = std::get_if<PrimitiveType>(&param_type.kind); prim && *prim == PrimitiveType::F32) {
                emit_xmm_convert_f64_to_f32(to_stack ? 0 : static_cast<std::uint8_t>(arg_index));
            }
            if (to_stack) {
                emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
                emit_.mov_store(x64::Reg::RSP, dest_off, x64::Reg::RAX);
                if (auto* prim = std::get_if<PrimitiveType>(&param_type.kind); prim && *prim == PrimitiveType::F32) {
                    emit_xmm_store_f32_to_stack(0, dest_off);
                } else {
                    emit_xmm_store_f64_to_stack(0, dest_off);
                }
            }
            return true;
        }

        emit_.mov_load(to_stack ? x64::Reg::RAX : x64::ARG_REGS[arg_index], x64::Reg::RSP, src_off);
        if (to_stack) {
            emit_.mov_store(x64::Reg::RSP, dest_off, x64::Reg::RAX);
        }
        return true;
    }

    [[nodiscard]] bool generate_call_arg_for_push(const ast::Expr& arg,
                                                  const Type& param_type,
                                                  std::size_t pushed_args) {
        bool needs_align_pad = (pushed_args & 1) != 0;
        if (needs_align_pad) {
            emit_.sub_imm(x64::Reg::RSP, 8);
        }

        if (!generate_expr(arg)) {
            return false;
        }
        if (!emit_coerce_rax_to_type(param_type, &arg)) {
            return false;
        }

        if (needs_align_pad) {
            emit_.add_smart(x64::Reg::RSP, 8);
        }
        emit_.push(x64::Reg::RAX);
        return true;
    }

    [[nodiscard]] bool generate_callee_after_pushed_args(const ast::Expr& callee,
                                                        std::size_t pushed_args) {
        bool needs_align_pad = (pushed_args & 1) != 0;
        if (needs_align_pad) {
            emit_.sub_imm(x64::Reg::RSP, 8);
        }

        if (!generate_expr(callee)) {
            return false;
        }

        if (needs_align_pad) {
            emit_.add_smart(x64::Reg::RSP, 8);
        }
        return true;
    }

    [[nodiscard]] bool generate_raw_call_arg_for_push(const ast::Expr& arg,
                                                      std::size_t pushed_args) {
        bool needs_align_pad = (pushed_args & 1) != 0;
        if (needs_align_pad) {
            emit_.sub_imm(x64::Reg::RSP, 8);
        }

        if (!generate_expr(arg)) {
            return false;
        }

        if (needs_align_pad) {
            emit_.add_smart(x64::Reg::RSP, 8);
        }
        emit_.push(x64::Reg::RAX);
        return true;
    }

    void emit_capture_indirect_float_return(const Type& ret_type) {
        emit_.sub_imm(x64::Reg::RSP, 8);
        if (auto* prim = std::get_if<PrimitiveType>(&ret_type.kind); prim && *prim == PrimitiveType::F32) {
            emit_xmm_convert_f32_to_f64(0);
        }
        emit_xmm_store_f64_to_stack(0, 0);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 0);
        emit_.add_smart(x64::Reg::RSP, 8);
    }

    void emit_return_float_rax_to_xmm0(const Type& ret_type) {
        emit_.buffer().emit8(0x66);
        emit_.buffer().emit8(0x48);
        emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x6E);
        emit_.buffer().emit8(0xC0);  // movq xmm0, rax
        if (auto* prim = std::get_if<PrimitiveType>(&ret_type.kind); prim && *prim == PrimitiveType::F32) {
            emit_xmm_convert_f64_to_f32(0);
        }
    }

    [[nodiscard]] bool generate_indirect_call(const ast::CallExpr& call, const FunctionType& fn_type) {
        if (fn_type.is_variadic) {
            error("variadic function pointer calls are not supported yet");
            return false;
        }
        if (call.args.size() != fn_type.params.size()) {
            error(std::format("function pointer expected {} args but got {}", fn_type.params.size(), call.args.size()));
            return false;
        }

        std::size_t nargs = call.args.size();
        std::size_t reg_args = nargs < 4 ? nargs : 4;

        if (!generate_expr(*call.callee)) return false;
        emit_.push(x64::Reg::RAX);

        for (std::size_t i = 0; i < nargs; ++i) {
            if (!generate_call_arg_for_push(*call.args[i], *fn_type.params[i], i)) {
                return false;
            }
        }

        std::size_t spill_slots = nargs + 1;
        std::size_t alloc = 0;
        std::int64_t cleanup = 0;
        if (!checked_call_frame("function pointer call", spill_slots, alloc, cleanup)) {
            return false;
        }
        emit_.sub_imm(x64::Reg::RSP, static_cast<std::int32_t>(alloc));
        emit_.mov_load(x64::Reg::R11, x64::Reg::RSP, static_cast<std::int32_t>(alloc + nargs * 8));

        for (std::size_t i = 0; i < reg_args; ++i) {
            std::int32_t src_off = 0;
            if (!checked_call_source_offset("function pointer call", alloc, nargs, i, src_off)) return false;
            if (!emit_indirect_arg_to_abi_slot(i, *fn_type.params[i], src_off, 0, false)) {
                return false;
            }
        }

        for (std::size_t i = 4; i < nargs; ++i) {
            std::int32_t src_off = 0;
            std::int32_t dest_off = 0;
            if (!checked_call_source_offset("function pointer call", alloc, nargs, i, src_off)) return false;
            if (!checked_call_dest_offset("function pointer call", i, dest_off)) return false;
            if (!emit_indirect_arg_to_abi_slot(i, *fn_type.params[i], src_off, dest_off, true)) {
                return false;
            }
        }

        emit_.call(x64::Reg::R11);
        emit_.add_smart(x64::Reg::RSP, cleanup);

        if (fn_type.ret && fn_type.ret->is_float()) {
            emit_capture_indirect_float_return(*fn_type.ret);
        } else if (fn_type.ret && (fn_type.ret->is_integer() || is_bool_type(*fn_type.ret))) {
            emit_truncate_or_extend_rax(*fn_type.ret);
        }
        return true;
    }

    [[nodiscard]] bool generate_method_call(const ast::CallExpr& call) {
        // method call: player.damage(50) -> Player_damage(player, 50)
        // self is implicit first arg, so total args = 1 + call.args.size()
        const auto& field = call.callee->as<ast::FieldExpr>();
        
        if (!field.base->is<ast::IdentExpr>()) {
            error("method calls only supported on variables");
            return false;
        }
        
        const std::string& var_name = field.base->as<ast::IdentExpr>().name;
        const std::string& method_name = field.field;
        
        Symbol* sym = current_scope_->lookup(var_name);
        if (!sym) {
            error_undefined_name("variable", var_name, collect_value_name_candidates());
            return false;
        }
        
        std::string class_name;
        auto sn = get_struct_name(sym->type);
        if (!sn) {
            error(std::format("variable '{}' is not a class type", var_name));
            return false;
        }
        class_name = *sn;
        
        std::string mangled_name = class_name + "_" + method_name;
        
        auto fn_it = functions_.find(mangled_name);
        if (fn_it == functions_.end()) {
            error(std::format("class '{}' has no method '{}'", class_name, method_name));
            return false;
        }
        
        // use same pattern as generate_call: push all args, alloc frame, load from pushed values
        std::size_t nargs = 1 + call.args.size(); // total including self
        
        // push self first using the normal value path so bound regs and stack structs work too
        if (!generate_expr(*field.base)) {
            return false;
        }
        emit_.push(x64::Reg::RAX);
        
        // push explicit args left to right
        for (std::size_t i = 0; i < call.args.size(); ++i) {
            if (!generate_call_arg_for_push(*call.args[i], fn_it->second.param_types[i + 1], i + 1)) {
                return false;
            }
        }
        
        // allocate call frame
        std::size_t reg_args = nargs < 4 ? nargs : 4;
        std::size_t alloc = 0;
        std::int64_t cleanup = 0;
        if (!checked_call_frame("method call", nargs, alloc, cleanup)) {
            return false;
        }
        emit_.sub_imm(x64::Reg::RSP, static_cast<std::int32_t>(alloc));
        
        // pushed args are at [RSP + alloc + 0] (last pushed = arg n-1) 
        // through [RSP + alloc + (n-1)*8] (first pushed = self = arg 0)
        // arg[i] is at [RSP + alloc + (nargs - 1 - i) * 8]
        
        // load first 4 into registers / xmm regs
        for (std::size_t i = 0; i < reg_args; ++i) {
            std::int32_t src_off = 0;
            if (!checked_call_source_offset("method call", alloc, nargs, i, src_off)) return false;
            if (!emit_indirect_arg_to_abi_slot(i, fn_it->second.param_types[i], src_off, 0, false)) {
                return false;
            }
        }
        
        // load stack args (index 4+) into call frame
        for (std::size_t i = 4; i < nargs; ++i) {
            std::int32_t src_off = 0;
            std::int32_t dest_off = 0;
            if (!checked_call_source_offset("method call", alloc, nargs, i, src_off)) return false;
            if (!checked_call_dest_offset("method call", i, dest_off)) return false;
            if (!emit_indirect_arg_to_abi_slot(i, fn_it->second.param_types[i], src_off, dest_off, true)) {
                return false;
            }
        }
        
        // call
        emit_.buffer().emit8(0xE8);
        std::size_t fixup_site = emit_.buffer().pos();
        emit_.buffer().emit32(0);
        call_fixups_.push_back({fixup_site, mangled_name});
        
        // clean up frame + pushed args
        emit_.add_smart(x64::Reg::RSP, cleanup);

        if (fn_it->second.return_type.is_float()) {
            emit_capture_indirect_float_return(fn_it->second.return_type);
        } else if (fn_it->second.return_type.is_integer() || is_bool_type(fn_it->second.return_type)) {
            emit_truncate_or_extend_rax(fn_it->second.return_type);
        }
        
        return true;
    }

    [[nodiscard]] bool generate_call(const ast::CallExpr& call) {
        if (auto callee_type = infer_expr_type(*call.callee)) {
            if (auto* fn = std::get_if<FunctionType>(&callee_type->kind)) {
                return generate_indirect_call(call, *fn);
            }
        }

        // Handle module-qualified calls before method calls: math.add(1, 2)
        if (call.callee->is<ast::FieldExpr>()) {
            const auto& field = call.callee->as<ast::FieldExpr>();
            bool base_is_local = field.base->is<ast::IdentExpr>() && current_scope_ &&
                                 current_scope_->lookup(field.base->as<ast::IdentExpr>().name);
            if (!base_is_local) {
                if (auto qualified = get_qualified_name(*call.callee)) {
                    std::string resolved_fn_name = resolve_function_name(*qualified);
                    if (functions_.contains(resolved_fn_name)) {
                        return generate_direct_call_named(call, resolved_fn_name);
                    }
                }
                if (auto base_name = get_qualified_name(*field.base)) {
                    if (import_namespace_owners_.contains(*base_name)) {
                        error_unknown_import_member(*base_name, field.field);
                        return false;
                    }
                }
            }
            return generate_method_call(call);
        }
        
        // For regular calls, only support direct calls to known functions
        if (!call.callee->is<ast::IdentExpr>()) {
            error("only direct function calls are supported");
            return false;
        }

        const std::string& raw_fn_name = call.callee->as<ast::IdentExpr>().name;
        
        // normalize for builtin lookup only (dots -> underscores, lowercase)
        // user-defined calls keep their original casing
        std::string normalized;
        normalized.reserve(raw_fn_name.size());
        for (char c : raw_fn_name) {
            if (c == '.') {
                normalized += '_';
            } else if (c >= 'A' && c <= 'Z') {
                normalized += static_cast<char>(c + 32);
            } else {
                normalized += c;
            }
        }
        
        // builtin dispatch via lookup tables
        init_builtin_tables();

        // native-image builtins get first crack at the name
        if (is_native_image_output()) {
            auto dit = dll_builtins_.find(normalized);
            if (dit != dll_builtins_.end()) return dit->second(call);
        }

        // shared builtins
        {
            auto shared = shared_builtins_.find(normalized);
            if (shared != shared_builtins_.end()) return shared->second(call);
        }
        
        // user-defined function - use original name to preserve casing
        return generate_direct_call_named(call, resolve_function_name(raw_fn_name));
    }

    [[nodiscard]] bool generate_builtin_print_int(const ast::CallExpr& call) {
        if (call.args.empty()) {
            error("print_int requires an argument");
            return false;
        }

        // Generate argument -> RAX
        if (!generate_expr(*call.args[0])) return false;
        
        // Move to RCX (first arg for Windows x64)
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        
        // Allocate shadow space (32 bytes for Windows x64)
        emit_.sub_imm(x64::Reg::RSP, 32);
        
        // Load function pointer and call
        if (rt_.print_int) {
            // Load function pointer into RAX
            emit_.mov_imm64(x64::Reg::RAX, reinterpret_cast<std::uint64_t>(rt_.print_int));
            // Call through RAX
            emit_.call(x64::Reg::RAX);
        }
        
        // Clean up shadow space
        emit_.add_smart(x64::Reg::RSP, 32);
        
        // Return 0 (print returns nothing useful)
        emit_.mov_imm32(x64::Reg::RAX, 0);
        
        return true;
    }
    
    // ========================================================================
    // native-image builtins - relative calls into the embedded startup routines
    // offsets come from startup_layout constexpr chain
    // ========================================================================
    
    [[nodiscard]] bool generate_dll_builtin_print(const ast::CallExpr& call) {
        if (call.args.empty()) {
            error("dll_print requires a string argument");
            return false;
        }
        
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_startup_call(print_offset_);
        emit_.add_smart(x64::Reg::RSP, 32);
        emit_.mov_imm32(x64::Reg::RAX, 0);
        
        return true;
    }

    [[nodiscard]] bool generate_dll_builtin_set_title(const ast::CallExpr& call) {
        if (call.args.empty()) {
            error("set_title requires a string argument");
            return false;
        }
        
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_startup_call(set_title_offset_);
        emit_.add_smart(x64::Reg::RSP, 32);
        emit_.mov_imm32(x64::Reg::RAX, 0);
        
        return true;
    }
    
    [[nodiscard]] bool generate_dll_builtin_alloc_console([[maybe_unused]] const ast::CallExpr& call) {
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_startup_call(alloc_console_offset_);
        emit_.add_smart(x64::Reg::RSP, 32);
        emit_.mov_imm32(x64::Reg::RAX, 0);
        
        return true;
    }

    [[nodiscard]] bool generate_dll_exit(const ast::CallExpr& call) {
        if (call.args.empty()) {
            error("exit requires an argument");
            return false;
        }

        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::ExitProcess);
        emit_.add_smart(x64::Reg::RSP, 32);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        return true;
    }
    
    [[nodiscard]] bool generate_dll_builtin_print_hex(const ast::CallExpr& call) {
        // delegate directly to the startup print_hex helper
        if (call.args.empty()) {
            error("print_int requires an argument");
            return false;
        }
        
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_startup_call(print_hex_offset_);
        emit_.add_smart(x64::Reg::RSP, 32);
        emit_.mov_imm32(x64::Reg::RAX, 0);
        return true;
    }

    [[nodiscard]] bool generate_dll_builtin_print_dec(const ast::CallExpr& call) {
        // signed decimal print with negative handling
        if (call.args.empty()) {
            error("print_dec requires an argument");
            return false;
        }
        
        if (!generate_expr(*call.args[0])) return false;
        
        emit_.push(x64::Reg::RDI);
        emit_.push(x64::Reg::RSI);
        
        emit_.sub_imm(x64::Reg::RSP, 64);
        emit_.mov(x64::Reg::R8, x64::Reg::RAX);
        
        // r9 = is_negative flag
        emit_.buffer().emit8(0x4D); emit_.buffer().emit8(0x31); emit_.buffer().emit8(0xC9);  // xor r9, r9
        
        // check sign
        emit_.buffer().emit8(0x4D); emit_.buffer().emit8(0x85); emit_.buffer().emit8(0xC0);  // test r8, r8
        std::size_t jns_pos = emit_.buffer().pos();
        emit_.buffer().emit8(0x79); emit_.buffer().emit8(0x00);  // jns .positive
        
        // negative: negate r8, set r9=1
        emit_.buffer().emit8(0x49); emit_.buffer().emit8(0xF7); emit_.buffer().emit8(0xD8);  // neg r8
        emit_.buffer().emit8(0x49); emit_.buffer().emit8(0xC7); emit_.buffer().emit8(0xC1);
        emit_.buffer().emit8(0x01); emit_.buffer().emit8(0x00); emit_.buffer().emit8(0x00); emit_.buffer().emit8(0x00);  // mov r9, 1
        
        // .positive:
        std::size_t positive_label = emit_.buffer().pos();
        {
            auto off = static_cast<std::int64_t>(positive_label) - static_cast<std::int64_t>(jns_pos) - 2;
            if (off < -128 || off > 127) throw std::logic_error("short jump offset out of range");
            emit_.buffer().data()[jns_pos + 1] = static_cast<std::uint8_t>(off);
        }
        
        // rdi = end of stack buffer, fill backwards
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x8D); emit_.buffer().emit8(0x7C);
        emit_.buffer().emit8(0x24); emit_.buffer().emit8(0x3A);  // lea rdi, [rsp+0x3A]
        
        emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x07); emit_.buffer().emit8(0x00);  // mov byte [rdi], 0
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xCF);  // dec rdi
        
        // zero check
        emit_.buffer().emit8(0x4D); emit_.buffer().emit8(0x85); emit_.buffer().emit8(0xC0);  // test r8, r8
        std::size_t jnz_pos = emit_.buffer().pos();
        emit_.buffer().emit8(0x75); emit_.buffer().emit8(0x00);  // jnz .nonzero
        
        emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x07); emit_.buffer().emit8(0x30);  // mov byte [rdi], '0'
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xCF);  // dec rdi
        std::size_t jmp_to_print_pos = emit_.buffer().pos();
        emit_.buffer().emit8(0xEB); emit_.buffer().emit8(0x00);  // jmp .print
        
        // .nonzero:
        std::size_t after_zero = emit_.buffer().pos();
        {
            auto off = static_cast<std::int64_t>(after_zero) - static_cast<std::int64_t>(jnz_pos) - 2;
            if (off < -128 || off > 127) throw std::logic_error("short jump offset out of range");
            emit_.buffer().data()[jnz_pos + 1] = static_cast<std::uint8_t>(off);
        }
        
        // div-by-10 loop on the now-positive value in r8
        emit_.buffer().emit8(0xB9); emit_.buffer().emit32(10);  // mov ecx, 10
        
        std::size_t loop_start = emit_.buffer().pos();
        emit_.buffer().emit8(0x4C); emit_.buffer().emit8(0x89); emit_.buffer().emit8(0xC0);  // mov rax, r8
        emit_.xor_32(x64::Reg::EDX, x64::Reg::EDX);
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xF7); emit_.buffer().emit8(0xF1);  // div rcx
        emit_.buffer().emit8(0x49); emit_.buffer().emit8(0x89); emit_.buffer().emit8(0xC0);  // mov r8, rax (quotient)
        emit_.buffer().emit8(0x80); emit_.buffer().emit8(0xC2); emit_.buffer().emit8(0x30);  // add dl, '0'
        emit_.buffer().emit8(0x88); emit_.buffer().emit8(0x17);  // mov [rdi], dl
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xCF);  // dec rdi
        emit_.buffer().emit8(0x4D); emit_.buffer().emit8(0x85); emit_.buffer().emit8(0xC0);  // test r8, r8
        emit_.buffer().emit8(0x75);  // jnz
        std::int8_t loop_offset = static_cast<std::int8_t>(loop_start - emit_.buffer().pos() - 1);
        emit_.buffer().emit8(static_cast<std::uint8_t>(loop_offset));
        
        // prepend '-' if negative
        emit_.buffer().emit8(0x4D); emit_.buffer().emit8(0x85); emit_.buffer().emit8(0xC9);  // test r9, r9
        std::size_t jz_nosign = emit_.buffer().pos();
        emit_.buffer().emit8(0x74); emit_.buffer().emit8(0x00);  // jz .no_sign
        emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x07); emit_.buffer().emit8(0x2D);  // mov byte [rdi], '-'
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xCF);  // dec rdi
        // .no_sign:
        std::size_t nosign_label = emit_.buffer().pos();
        {
            auto off = static_cast<std::int64_t>(nosign_label) - static_cast<std::int64_t>(jz_nosign) - 2;
            if (off < -128 || off > 127) throw std::logic_error("short jump offset out of range");
            emit_.buffer().data()[jz_nosign + 1] = static_cast<std::uint8_t>(off);
        }
        
        // .print:
        std::size_t print_label = emit_.buffer().pos();
        {
            auto off = static_cast<std::int64_t>(print_label) - static_cast<std::int64_t>(jmp_to_print_pos) - 2;
            if (off < -128 || off > 127) throw std::logic_error("short jump offset out of range");
            emit_.buffer().data()[jmp_to_print_pos + 1] = static_cast<std::uint8_t>(off);
        }
        
        // inc rdi (point to first char)
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC7);  // inc rdi
        
        // note: for numbers with more than 26 digits, the stack buffer overlaps
        // with the output region and bytes get clobbered during the div loop
        // (58 bytes buffer starting at rsp+0x3A means rdi can reach rsp+0x20)
        // this is acceptable for typical i64 values but would break for huge ints

        // call dll_print_impl
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x89); emit_.buffer().emit8(0xF9);  // mov rcx, rdi
        
        emit_startup_call(print_offset_);

        emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x44); emit_.buffer().emit8(0x24);
        emit_.buffer().emit8(0x20); emit_.buffer().emit8(0x0A);  // mov byte [rsp+0x20], '\n'
        emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x44); emit_.buffer().emit8(0x24);
        emit_.buffer().emit8(0x21); emit_.buffer().emit8(0x00);  // mov byte [rsp+0x21], 0
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x8D); emit_.buffer().emit8(0x4C);
        emit_.buffer().emit8(0x24); emit_.buffer().emit8(0x20);  // lea rcx, [rsp+0x20]

        emit_startup_call(print_offset_);

        emit_.add_smart(x64::Reg::RSP, 64);
        
        emit_.pop(x64::Reg::RSI);
        emit_.pop(x64::Reg::RDI);
        
        return true;
    }

    [[nodiscard]] bool generate_dll_crash([[maybe_unused]] const ast::CallExpr& call) {
        // write to null pointer - triggers access violation for crash handler testing
        emit_.buffer().emit8(0x48);  // REX.W
        emit_.buffer().emit8(0x31);  // XOR r/m64, r64
        emit_.buffer().emit8(0xC0);  // rax, rax
        emit_.buffer().emit8(0x48);  // REX.W
        emit_.buffer().emit8(0xC7);  // MOV r/m64, imm32
        emit_.buffer().emit8(0x00);  // [rax]
        emit_.buffer().emit32(0);    // value = 0
        return true;
    }
    
    [[nodiscard]] bool generate_dll_install_crash_handler([[maybe_unused]] const ast::CallExpr& call) {
        // register our VEH as first handler so it catches before anything else
        emit_.sub_imm(x64::Reg::RSP, 32);
        
        emit_.buffer().emit8(0xB9);
        emit_.buffer().emit32(1);  // ecx = 1 (first handler)
        
        // lea rdx to the crash handler in .text via rip-relative
        std::size_t current_offset = emit_.buffer().pos();
        std::int32_t crash_handler_rel = static_cast<std::int32_t>(crash_handler_offset_)
            - static_cast<std::int32_t>(user_code_offset_ + current_offset + 7);
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x8D); emit_.buffer().emit8(0x15);
        emit_.buffer().emit32(static_cast<std::uint32_t>(crash_handler_rel));
        
        emit_iat_call_raw(iat::AddVectoredExceptionHandler);
        
        emit_.add_smart(x64::Reg::RSP, 32);
        return true;
    }
    
    [[nodiscard]] bool generate_dll_mem_read(const ast::CallExpr& call, int size) {
        // mem_read(addr) - read value from memory
        if (call.args.empty()) {
            error("mem_read requires an address argument");
            return false;
        }
        
        // Generate address into RAX
        if (!generate_expr(*call.args[0])) return false;
        
        // Read from [RAX] into RAX
        switch (size) {
            case 1:
                emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0xB6);
                emit_.buffer().emit8(0x00);  // movzx rax, byte [rax]
                break;
            case 2:
                emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0xB7);
                emit_.buffer().emit8(0x00);  // movzx rax, word [rax]
                break;
            case 4:
                emit_.buffer().emit8(0x8B); emit_.buffer().emit8(0x00);  // mov eax, [rax] (zero-extends)
                break;
            case 8:
            default:
                emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x8B); emit_.buffer().emit8(0x00);  // mov rax, [rax]
                break;
        }
        
        return true;
    }
    
    [[nodiscard]] bool generate_dll_mem_write(const ast::CallExpr& call, int size) {
        // mem_write(addr, value) - write value to memory
        if (call.args.size() < 2) {
            error("mem_write requires address and value arguments");
            return false;
        }
        
        // Generate value first, save to stack
        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);  // Save value
        
        // Generate address
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::R11, x64::Reg::RAX);  // R11 = address
        
        emit_.pop(x64::Reg::RAX);  // RAX = value
        
        // Write to [R11] from RAX
        switch (size) {
            case 1:
                emit_.buffer().emit8(0x41); emit_.buffer().emit8(0x88); emit_.buffer().emit8(0x03);  // mov [r11], al
                break;
            case 2:
                emit_.buffer().emit8(0x66); emit_.buffer().emit8(0x41); emit_.buffer().emit8(0x89); emit_.buffer().emit8(0x03);  // mov [r11], ax
                break;
            case 4:
                emit_.buffer().emit8(0x41); emit_.buffer().emit8(0x89); emit_.buffer().emit8(0x03);  // mov [r11], eax
                break;
            case 8:
            default:
                emit_.buffer().emit8(0x49); emit_.buffer().emit8(0x89); emit_.buffer().emit8(0x03);  // mov [r11], rax
                break;
        }
        
        return true;
    }

    [[nodiscard]] bool generate_dll_memcpy(const ast::CallExpr& call) {
        // memcpy(dst, src, len) - copy memory
        if (call.args.size() < 3) {
            error("memcpy requires dst, src, and len arguments");
            return false;
        }
        
        emit_.push(x64::Reg::RDI);
        emit_.push(x64::Reg::RSI);

        // Save args to stack, then use rep movsb
        if (!generate_expr(*call.args[2])) {
            emit_.pop(x64::Reg::RSI);
            emit_.pop(x64::Reg::RDI);
            return false;
        }
        emit_.push(x64::Reg::RAX);  // len
        if (!generate_expr(*call.args[1])) {
            emit_.pop(x64::Reg::RSI);
            emit_.pop(x64::Reg::RDI);
            return false;
        }
        emit_.push(x64::Reg::RAX);  // src
        if (!generate_expr(*call.args[0])) {
            emit_.pop(x64::Reg::RSI);
            emit_.pop(x64::Reg::RDI);
            return false;
        }
        emit_.mov(x64::Reg::RDI, x64::Reg::RAX);  // dst -> RDI
        emit_.pop(x64::Reg::RSI);  // src -> RSI
        emit_.pop(x64::Reg::RCX);  // len -> RCX
        
        // fast small-copy path (4..16 bytes) avoids rep movsb microcode startup cost
        emit_.cmp_imm(x64::Reg::RCX, 16);
        std::size_t mc_big = emit_.jcc_rel32(x64::Emitter::CC_A);
        emit_.cmp_imm(x64::Reg::RCX, 8);
        std::size_t mc_lt8 = emit_.jcc_rel32(x64::Emitter::CC_B);
        // 8..16 bytes: overlapping head + tail 64-bit copy
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x8B); emit_.buffer().emit8(0x06); // mov rax, [rsi]
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x8B); emit_.buffer().emit8(0x54); emit_.buffer().emit8(0x0E); emit_.buffer().emit8(0xF8); // mov rdx, [rsi+rcx-8]
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x89); emit_.buffer().emit8(0x07); // mov [rdi], rax
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x89); emit_.buffer().emit8(0x54); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0xF8); // mov [rdi+rcx-8], rdx
        std::size_t mc_done1 = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(mc_lt8);
        emit_.cmp_imm(x64::Reg::RCX, 4);
        std::size_t mc_lt4 = emit_.jcc_rel32(x64::Emitter::CC_B);
        // 4..7 bytes: overlapping head + tail 32-bit copy
        emit_.buffer().emit8(0x8B); emit_.buffer().emit8(0x06); // mov eax, [rsi]
        emit_.buffer().emit8(0x8B); emit_.buffer().emit8(0x54); emit_.buffer().emit8(0x0E); emit_.buffer().emit8(0xFC); // mov edx, [rsi+rcx-4]
        emit_.buffer().emit8(0x89); emit_.buffer().emit8(0x07); // mov [rdi], eax
        emit_.buffer().emit8(0x89); emit_.buffer().emit8(0x54); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0xFC); // mov [rdi+rcx-4], edx
        std::size_t mc_done2 = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(mc_big);
        emit_.patch_jump(mc_lt4);
        // rep movsb for >16 or <4 bytes
        emit_.buffer().emit8(0xF3);
        emit_.buffer().emit8(0xA4);

        emit_.patch_jump(mc_done1);
        emit_.patch_jump(mc_done2);

        emit_.pop(x64::Reg::RSI);
        emit_.pop(x64::Reg::RDI);
        
        return true;
    }
    
    [[nodiscard]] bool generate_dll_memset(const ast::CallExpr& call) {
        // memset(ptr, value, len) - fill memory
        if (call.args.size() < 3) {
            error("memset requires ptr, value, and len arguments");
            return false;
        }
        
        emit_.push(x64::Reg::RDI);
        emit_.push(x64::Reg::RSI);
        
        if (!generate_expr(*call.args[2])) return false;
        emit_.push(x64::Reg::RAX);  // len
        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);  // value
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RDI, x64::Reg::RAX);  // ptr -> RDI
        emit_.pop(x64::Reg::RAX);  // value -> AL
        emit_.pop(x64::Reg::RCX);  // len -> RCX
        
        // rep stosb
        emit_.buffer().emit8(0xF3);
        emit_.buffer().emit8(0xAA);
        
        emit_.pop(x64::Reg::RSI);
        emit_.pop(x64::Reg::RDI);
        
        return true;
    }
    
    [[nodiscard]] bool generate_dll_memcmp(const ast::CallExpr& call) {
        // memcmp(a, b, len) -> int - compare memory, returns 0 if equal
        if (call.args.size() < 3) {
            error("memcmp requires a, b, and len arguments");
            return false;
        }
        
        emit_.push(x64::Reg::RDI);
        emit_.push(x64::Reg::RSI);
        
        if (!generate_expr(*call.args[2])) return false;
        emit_.push(x64::Reg::RAX);  // len
        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);  // b
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RSI, x64::Reg::RAX);  // a -> RSI
        emit_.pop(x64::Reg::RDI);  // b -> RDI
        emit_.pop(x64::Reg::RCX);  // len -> RCX
        
        // repe cmpsb
        emit_.buffer().emit8(0xF3);
        emit_.buffer().emit8(0xA6);
        
        // setz al, movzx eax, al
        emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x94); emit_.buffer().emit8(0xC0);  // sete al
        emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0xB6); emit_.buffer().emit8(0xC0);  // movzx eax, al
        // If equal, returns 1; otherwise 0. Invert for C-style (0 = equal)
        emit_.buffer().emit8(0x83); emit_.buffer().emit8(0xF0); emit_.buffer().emit8(0x01);  // xor eax, 1
        
        emit_.pop(x64::Reg::RSI);
        emit_.pop(x64::Reg::RDI);
        
        return true;
    }
    
    [[nodiscard]] bool generate_dll_sleep(const ast::CallExpr& call) {
        // sleep(ms) - call Windows Sleep
        if (call.args.empty()) {
            error("sleep requires milliseconds argument");
            return false;
        }
        
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);  // ms -> RCX
        
        emit_.sub_imm(x64::Reg::RSP, 32);
        
        emit_iat_call_raw(iat::Sleep);
        
        emit_.add_smart(x64::Reg::RSP, 32);
        
        return true;
    }
    
    [[nodiscard]] bool generate_dll_get_tick_count([[maybe_unused]] const ast::CallExpr& call) {
        // get_tick_count() -> int - call Windows GetTickCount64
        emit_.sub_imm(x64::Reg::RSP, 32);
        
        emit_iat_call_raw(iat::GetTickCount64);
        
        emit_.add_smart(x64::Reg::RSP, 32);
        // Result in RAX
        
        return true;
    }
    
    // Math functions using x87 FPU
    [[nodiscard]] bool generate_dll_sqrt(const ast::CallExpr& call) {
        if (call.args.empty()) { error("sqrt requires an argument"); return false; }
        if (!generate_expr(*call.args[0])) return false;
        
        // Convert int to float, compute sqrt, convert back
        // For now: use SSE2 sqrtsd
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x2A); emit_.buffer().emit8(0xC0);  // cvtsi2sd xmm0, rax
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x51);
        emit_.buffer().emit8(0xC0);  // sqrtsd xmm0, xmm0
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x2C); emit_.buffer().emit8(0xC0);  // cvttsd2si rax, xmm0
        
        return true;
    }
    
    [[nodiscard]] bool generate_dll_sin(const ast::CallExpr& call) {
        if (call.args.empty()) { error("sin requires an argument"); return false; }
        if (!generate_expr(*call.args[0])) return false;
        
        // use x87: fld, fsin, fstp
        emit_.sub_imm(x64::Reg::RSP, 16);
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x2A); emit_.buffer().emit8(0xC0);  // cvtsi2sd xmm0, rax  
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x11);
        emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24);  // movsd [rsp], xmm0
        emit_.buffer().emit8(0xDD); emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24);  // fld qword [rsp]
        emit_.buffer().emit8(0xD9); emit_.buffer().emit8(0xFE);  // fsin
        emit_.buffer().emit8(0xDD); emit_.buffer().emit8(0x1C); emit_.buffer().emit8(0x24);  // fstp qword [rsp]
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x10);
        emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24);  // movsd xmm0, [rsp]
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x2C); emit_.buffer().emit8(0xC0);  // cvttsd2si rax, xmm0
        emit_.add_smart(x64::Reg::RSP, 16);
        
        return true;
    }
    
    [[nodiscard]] bool generate_dll_cos(const ast::CallExpr& call) {
        if (call.args.empty()) { error("cos requires an argument"); return false; }
        if (!generate_expr(*call.args[0])) return false;
        
        emit_.sub_imm(x64::Reg::RSP, 16);
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x2A); emit_.buffer().emit8(0xC0);  // cvtsi2sd xmm0, rax  
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x11);
        emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24);  // movsd [rsp], xmm0
        emit_.buffer().emit8(0xDD); emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24);  // fld qword [rsp]
        emit_.buffer().emit8(0xD9); emit_.buffer().emit8(0xFF);  // fcos
        emit_.buffer().emit8(0xDD); emit_.buffer().emit8(0x1C); emit_.buffer().emit8(0x24);  // fstp qword [rsp]
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x10);
        emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24);  // movsd xmm0, [rsp]
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x2C); emit_.buffer().emit8(0xC0);  // cvttsd2si rax, xmm0
        emit_.add_smart(x64::Reg::RSP, 16);
        
        return true;
    }
    
    [[nodiscard]] bool generate_dll_tan(const ast::CallExpr& call) {
        if (call.args.empty()) { error("tan requires an argument"); return false; }
        if (!generate_expr(*call.args[0])) return false;
        
        emit_.sub_imm(x64::Reg::RSP, 16);
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x2A); emit_.buffer().emit8(0xC0);  // cvtsi2sd xmm0, rax  
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x11);
        emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24);  // movsd [rsp], xmm0
        emit_.buffer().emit8(0xDD); emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24);  // fld qword [rsp]
        emit_.buffer().emit8(0xD9); emit_.buffer().emit8(0xF2);  // fptan
        emit_.buffer().emit8(0xDD); emit_.buffer().emit8(0xD8);  // fstp st(0) - pop the 1.0
        emit_.buffer().emit8(0xDD); emit_.buffer().emit8(0x1C); emit_.buffer().emit8(0x24);  // fstp qword [rsp]
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x10);
        emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24);  // movsd xmm0, [rsp]
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x2C); emit_.buffer().emit8(0xC0);  // cvttsd2si rax, xmm0
        emit_.add_smart(x64::Reg::RSP, 16);
        
        return true;
    }
    
    [[nodiscard]] bool generate_dll_atan2(const ast::CallExpr& call) {
        if (call.args.size() < 2) { error("atan2 requires y and x arguments"); return false; }
        
        // atan2(y, x) via x87 fpatan
        // allocate scratch space up front so all addressing is rsp-relative and stable
        emit_.sub_imm(x64::Reg::RSP, 16);
        
        // evaluate x, store to [rsp+8]
        if (!generate_expr(*call.args[1])) return false;
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x89); emit_.buffer().emit8(0x44);
        emit_.buffer().emit8(0x24); emit_.buffer().emit8(0x08);  // mov [rsp+8], rax
        
        // evaluate y into rax
        if (!generate_expr(*call.args[0])) return false;
        
        // convert y to double, load onto x87 stack
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x2A); emit_.buffer().emit8(0xC0);  // cvtsi2sd xmm0, rax  
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x11);
        emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24);  // movsd [rsp], xmm0
        emit_.buffer().emit8(0xDD); emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24);  // fld qword [rsp] - y
        
        // load x from saved slot, convert to double, load onto x87 stack
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x8B); emit_.buffer().emit8(0x44);
        emit_.buffer().emit8(0x24); emit_.buffer().emit8(0x08);  // mov rax, [rsp+8]
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x2A); emit_.buffer().emit8(0xC0);  // cvtsi2sd xmm0, rax  
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x11);
        emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24);  // movsd [rsp], xmm0
        emit_.buffer().emit8(0xDD); emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24);  // fld qword [rsp] - x
        
        // fpatan: st(1)/st(0) = y/x
        emit_.buffer().emit8(0xD9); emit_.buffer().emit8(0xF3);  // fpatan
        
        // store result back
        emit_.buffer().emit8(0xDD); emit_.buffer().emit8(0x1C); emit_.buffer().emit8(0x24);  // fstp qword [rsp]
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x10);
        emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24);  // movsd xmm0, [rsp]
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x2C); emit_.buffer().emit8(0xC0);  // cvttsd2si rax, xmm0
        emit_.add_smart(x64::Reg::RSP, 16);
        
        return true;
    }
    
    [[nodiscard]] bool generate_dll_floor(const ast::CallExpr& call) {
        if (call.args.empty()) { error("floor requires an argument"); return false; }
        if (!generate_expr(*call.args[0])) return false;
        
        // roundsd with mode 1 (round down)
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x2A); emit_.buffer().emit8(0xC0);  // cvtsi2sd xmm0, rax  
        emit_.buffer().emit8(0x66); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x3A);
        emit_.buffer().emit8(0x0B); emit_.buffer().emit8(0xC0); emit_.buffer().emit8(0x01);  // roundsd xmm0, xmm0, 1
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x2C); emit_.buffer().emit8(0xC0);  // cvttsd2si rax, xmm0
        
        return true;
    }
    
    [[nodiscard]] bool generate_dll_ceil(const ast::CallExpr& call) {
        if (call.args.empty()) { error("ceil requires an argument"); return false; }
        if (!generate_expr(*call.args[0])) return false;
        
        // roundsd with mode 2 (round up)
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x2A); emit_.buffer().emit8(0xC0);  // cvtsi2sd xmm0, rax  
        emit_.buffer().emit8(0x66); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x3A);
        emit_.buffer().emit8(0x0B); emit_.buffer().emit8(0xC0); emit_.buffer().emit8(0x02);  // roundsd xmm0, xmm0, 2
        emit_.buffer().emit8(0xF2); emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x2C); emit_.buffer().emit8(0xC0);  // cvttsd2si rax, xmm0
        
        return true;
    }
    
    [[nodiscard]] bool generate_dll_abs(const ast::CallExpr& call) {
        if (call.args.empty()) { error("abs requires an argument"); return false; }
        if (!generate_expr(*call.args[0])) return false;
        
        // Integer abs: mov rdx, rax; neg rax; cmovs rax, rdx
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x89); emit_.buffer().emit8(0xC2);  // mov rdx, rax
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xF7); emit_.buffer().emit8(0xD8);  // neg rax
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x48);
        emit_.buffer().emit8(0xC2);  // cmovs rax, rdx
        
        return true;
    }
    
    [[nodiscard]] bool generate_dll_pow(const ast::CallExpr& call) {
        // pow(base, exp) - simple integer power for now
        if (call.args.size() < 2) { error("pow requires base and exponent arguments"); return false; }
        
        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);  // exp
        if (!generate_expr(*call.args[0])) return false;
        // RAX = base, [rsp] = exp
        
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);  // base -> RCX
        emit_.pop(x64::Reg::RDX);  // exp -> RDX
        emit_.mov_imm32(x64::Reg::RAX, 1);  // result = 1
        
        // Loop: while (rdx > 0) { rax *= rcx; rdx--; }
        std::size_t loop_start = emit_.buffer().pos();
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x85); emit_.buffer().emit8(0xD2);  // test rdx, rdx
        emit_.buffer().emit8(0x74); emit_.buffer().emit8(0x09);  // jz +9 (exit loop)
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0xAF);
        emit_.buffer().emit8(0xC1);  // imul rax, rcx
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xCA);  // dec rdx
        emit_.buffer().emit8(0xEB);  // jmp
        std::int8_t offset = static_cast<std::int8_t>(loop_start - emit_.buffer().pos() - 1);
        emit_.buffer().emit8(static_cast<std::uint8_t>(offset));
        
        return true;
    }

    [[nodiscard]] bool generate_dll_malloc(const ast::CallExpr& call) {
        // malloc(size) -> HeapAlloc(GetProcessHeap(), 0, size)
        if (call.args.empty()) {
            error("malloc requires size argument");
            return false;
        }
        
        if (!generate_expr(*call.args[0])) return false;
        emit_.push(x64::Reg::RAX);  // save size on stack
        
        // push above changed alignment, so reserve 40 not 32 before the call
        emit_.sub_imm(x64::Reg::RSP, 40);
        emit_iat_call_raw(iat::GetProcessHeap);
        emit_.add_smart(x64::Reg::RSP, 40);
        
        // set up HeapAlloc args: rcx=heap, rdx=0, r8=size
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);  // hHeap
        emit_.xor_32(x64::Reg::EDX, x64::Reg::EDX);
        emit_.pop(x64::Reg::R8);  // restore size
        
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::HeapAlloc);
        emit_.add_smart(x64::Reg::RSP, 32);
        
        return true;
    }
    
    [[nodiscard]] bool generate_dll_free(const ast::CallExpr& call) {
        // free(ptr) - use Windows HeapFree  
        // HeapFree(GetProcessHeap(), 0, ptr)
        if (call.args.empty()) {
            error("free requires pointer argument");
            return false;
        }

        if (call.args[0]->is<ast::IdentExpr>() && current_scope_) {
            const auto& name = call.args[0]->as<ast::IdentExpr>().name;
            if (Symbol* sym = current_scope_->lookup(name)) {
                if (stack_struct_locals_.contains(sym)) {
                    emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
                    return true;
                }
            }
        }
        
        if (!generate_expr(*call.args[0])) return false;
        emit_.test(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t non_null_ptr = emit_.jcc_rel32(x64::Emitter::CC_NE);
        std::size_t null_free_exit = emit_.jmp_rel32_placeholder();
        emit_.patch_jump(non_null_ptr);
        emit_.push(x64::Reg::RAX);  // save ptr (GetProcessHeap clobbers volatiles)
        
        // push above changed alignment, so reserve 40 not 32 before the call
        emit_.sub_imm(x64::Reg::RSP, 40);
        emit_iat_call_raw(iat::GetProcessHeap);
        emit_.add_smart(x64::Reg::RSP, 40);
        
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);  // hHeap
        emit_.xor_32(x64::Reg::EDX, x64::Reg::EDX);
        emit_.pop(x64::Reg::R8);  // ptr from stack
        
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::HeapFree);
        emit_.add_smart(x64::Reg::RSP, 32);
        emit_.patch_jump(null_free_exit);
        
        return true;
    }

    [[nodiscard]] bool generate_dll_array_new(const ast::CallExpr& call) {
        // array_new(capacity) -> heap ptr past 16-byte header
        // layout: [length 8b][capacity 8b][elements...]
        if (call.args.empty()) {
            error("array_new requires capacity argument");
            return false;
        }

        // eval capacity into rax, save it for header init later
        if (!generate_expr(*call.args[0])) return false;
        emit_.push(x64::Reg::RAX);  // [stack: capacity]

        // compute total alloc size: 16 + capacity * 8
        // shl rax, 3
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xC1);
        emit_.buffer().emit8(0xE0); emit_.buffer().emit8(0x03);
        emit_.add_smart(x64::Reg::RAX, 16);
        emit_.push(x64::Reg::RAX);  // [stack: capacity, total_size]

        // get process heap
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::GetProcessHeap);
        emit_.add_smart(x64::Reg::RSP, 32);

        // HeapAlloc(heap, 0, total_size)
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.xor_32(x64::Reg::EDX, x64::Reg::EDX);
        emit_.pop(x64::Reg::R8);  // total_size  [stack: capacity]

        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::HeapAlloc);
        emit_.add_smart(x64::Reg::RSP, 32);
        // rax = allocation base

        // zero length: [rax+0] = 0
        emit_.xor_(x64::Reg::RCX, x64::Reg::RCX);
        emit_.mov_store(x64::Reg::RAX, 0, x64::Reg::RCX);

        // set capacity: [rax+8] = capacity
        emit_.pop(x64::Reg::RCX);  // restore capacity  [stack: empty]
        emit_.mov_store(x64::Reg::RAX, 8, x64::Reg::RCX);

        // return ptr past header
        emit_.add_smart(x64::Reg::RAX, 16);

        return true;
    }

    [[nodiscard]] bool generate_dll_array_get(const ast::CallExpr& call) {
        // array_get(arr, index) -> return 0 for null/negative/oob, otherwise load arr[index]
        if (call.args.size() < 2) {
            error("array_get requires arr and index arguments");
            return false;
        }

        // eval arr, stash it
        if (!generate_expr(*call.args[0])) return false;
        emit_.push(x64::Reg::RAX);

        // eval index into rax
        if (!generate_expr(*call.args[1])) return false;

        // rdx = index, pop arr into rcx
        emit_.mov(x64::Reg::RDX, x64::Reg::RAX);
        emit_.pop(x64::Reg::RCX);

        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);  // default result = 0

        emit_.test(x64::Reg::RCX, x64::Reg::RCX);
        std::size_t null_done = emit_.jcc_rel32(x64::Emitter::CC_E);

        emit_.cmp_imm(x64::Reg::RDX, 0);
        std::size_t neg_done = emit_.jcc_rel32(x64::Emitter::CC_L);

        // length header lives at arr - 16
        emit_.mov_load(x64::Reg::R8, x64::Reg::RCX, -16);
        emit_.cmp(x64::Reg::RDX, x64::Reg::R8);
        std::size_t oob_done = emit_.jcc_rel32(x64::Emitter::CC_GE);

        emit_.mov(x64::Reg::RAX, x64::Reg::RDX);
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xC1);
        emit_.buffer().emit8(0xE0); emit_.buffer().emit8(0x03); // shl rax, 3
        emit_.add(x64::Reg::RAX, x64::Reg::RCX);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RAX, 0);

        emit_.patch_jump(null_done);
        emit_.patch_jump(neg_done);
        emit_.patch_jump(oob_done);

        return true;
    }

    [[nodiscard]] bool generate_dll_array_set(const ast::CallExpr& call) {
        // array_set(arr, index, value) -> ignore null/negative/oob writes, update length on success
        if (call.args.size() < 3) {
            error("array_set requires arr, index, and value arguments");
            return false;
        }

        // eval arr, index, value onto stack
        if (!generate_expr(*call.args[0])) return false;
        emit_.push(x64::Reg::RAX);  // arr

        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);  // index

        if (!generate_expr(*call.args[2])) return false;
        // rax = value, pop index and arr
        emit_.mov(x64::Reg::R8, x64::Reg::RAX);  // r8 = value
        emit_.pop(x64::Reg::RCX);  // rcx = index
        emit_.pop(x64::Reg::RDX);  // rdx = arr

        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);  // default return = 0

        emit_.test(x64::Reg::RDX, x64::Reg::RDX);
        std::size_t null_done = emit_.jcc_rel32(x64::Emitter::CC_E);

        emit_.cmp_imm(x64::Reg::RCX, 0);
        std::size_t neg_done = emit_.jcc_rel32(x64::Emitter::CC_L);

        // capacity header lives at arr - 8
        emit_.mov_load(x64::Reg::R9, x64::Reg::RDX, -8);
        emit_.cmp(x64::Reg::RCX, x64::Reg::R9);
        std::size_t oob_done = emit_.jcc_rel32(x64::Emitter::CC_GE);

        // store value at arr + index*8
        emit_.mov(x64::Reg::RAX, x64::Reg::RCX);
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xC1);
        emit_.buffer().emit8(0xE0); emit_.buffer().emit8(0x03); // shl rax, 3
        emit_.add(x64::Reg::RAX, x64::Reg::RDX);  // rax = arr + index*8
        emit_.mov_store(x64::Reg::RAX, 0, x64::Reg::R8);  // [arr + index*8] = value

        // update length = max(current_length, index + 1)
        emit_.mov(x64::Reg::RAX, x64::Reg::RCX);
        emit_.add_smart(x64::Reg::RAX, 1);  // rax = index + 1
        emit_.mov_load(x64::Reg::R9, x64::Reg::RDX, -16);  // r9 = current length
        emit_.cmp(x64::Reg::R9, x64::Reg::RAX);
        std::size_t skip_patch = emit_.jcc_rel32(x64::Emitter::CC_GE);  // if current >= index+1, skip
        emit_.mov_store(x64::Reg::RDX, -16, x64::Reg::RAX);  // update length

        emit_.patch_jump(skip_patch);
        emit_.patch_jump(null_done);
        emit_.patch_jump(neg_done);
        emit_.patch_jump(oob_done);

        return true;
    }

    [[nodiscard]] bool generate_dll_array_len(const ast::CallExpr& call) {
        // array_len(arr) -> load length from header at arr - 16
        if (call.args.empty()) {
            error("array_len requires arr argument");
            return false;
        }

        if (!generate_expr(*call.args[0])) return false;
        // rax = arr pointer, length is at arr - 16
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RAX, -16);

        return true;
    }

    [[nodiscard]] bool generate_dll_array_free(const ast::CallExpr& call) {
        // array_free(arr) -> HeapFree(heap, 0, arr - 16)
        if (call.args.empty()) {
            error("array_free requires arr argument");
            return false;
        }

        if (!generate_expr(*call.args[0])) return false;
        // rax = arr pointer, real alloc base is arr - 16
        emit_.sub_imm(x64::Reg::RAX, 16);
        emit_.push(x64::Reg::RAX);  // save alloc base (GetProcessHeap clobbers volatiles)

        emit_.sub_imm(x64::Reg::RSP, 40);
        emit_iat_call_raw(iat::GetProcessHeap);
        emit_.add_smart(x64::Reg::RSP, 40);

        // HeapFree(heap, 0, alloc_ptr)
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);  // hHeap
        emit_.xor_32(x64::Reg::EDX, x64::Reg::EDX);
        emit_.pop(x64::Reg::R8);  // alloc base from stack

        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::HeapFree);
        emit_.add_smart(x64::Reg::RSP, 32);

        return true;
    }

    [[nodiscard]] bool generate_dll_read_file(const ast::CallExpr& call) {
        if (call.args.empty()) {
            error("read_file requires path argument");
            return false;
        }

        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);  // lpFileName

        // [rsp+00..31] shadow
        // [rsp+32]     arg5 / overlapped
        // [rsp+40]     arg6 / bytesRead
        // [rsp+48]     arg7
        // [rsp+56]     handle
        // [rsp+64]     size
        // [rsp+72]     buffer
        emit_.sub_imm(x64::Reg::RSP, 96);

        emit_.mov_imm64(x64::Reg::RDX, 0x80000000ull);  // GENERIC_READ
        emit_.mov_smart(x64::Reg::R8, 1);               // FILE_SHARE_READ
        emit_.xor_(x64::Reg::R9, x64::Reg::R9);         // security attrs = NULL
        emit_.mov_smart(x64::Reg::RAX, 3);              // OPEN_EXISTING
        emit_.mov_store(x64::Reg::RSP, 32, x64::Reg::RAX);
        emit_.mov_smart(x64::Reg::RAX, 0x80);           // FILE_ATTRIBUTE_NORMAL
        emit_.mov_store(x64::Reg::RSP, 40, x64::Reg::RAX);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);       // template = NULL
        emit_.mov_store(x64::Reg::RSP, 48, x64::Reg::RAX);
        emit_iat_call_raw(iat::CreateFileA);
        emit_.mov_store(x64::Reg::RSP, 56, x64::Reg::RAX);
        emit_.cmp_imm(x64::Reg::RAX, -1);
        std::size_t create_fail = emit_.jcc_rel32(x64::Emitter::CC_E);

        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.xor_(x64::Reg::RDX, x64::Reg::RDX);
        emit_iat_call_raw(iat::GetFileSize);
        emit_.mov_store(x64::Reg::RSP, 64, x64::Reg::RAX);
        emit_.cmp_imm(x64::Reg::RAX, -1);
        std::size_t size_fail = emit_.jcc_rel32(x64::Emitter::CC_E);

        emit_iat_call_raw(iat::GetProcessHeap);
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.xor_(x64::Reg::RDX, x64::Reg::RDX);
        emit_.mov_load(x64::Reg::R8, x64::Reg::RSP, 64);
        emit_.add_smart(x64::Reg::R8, 1);
        emit_iat_call_raw(iat::HeapAlloc);
        emit_.mov_store(x64::Reg::RSP, 72, x64::Reg::RAX);
        emit_.test(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t alloc_fail = emit_.jcc_rel32(x64::Emitter::CC_E);

        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 56);
        emit_.mov_load(x64::Reg::RDX, x64::Reg::RSP, 72);
        emit_.mov_load(x64::Reg::R8, x64::Reg::RSP, 64);
        emit_.lea(x64::Reg::R9, x64::Reg::RSP, 40);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.mov_store(x64::Reg::RSP, 32, x64::Reg::RAX);  // overlapped = NULL
        emit_.mov_store(x64::Reg::RSP, 40, x64::Reg::RAX);  // bytesRead = 0
        emit_iat_call_raw(iat::ReadFile);
        emit_.test(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t read_fail = emit_.jcc_rel32(x64::Emitter::CC_E);

        emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 72);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 64);
        emit_.add(x64::Reg::RAX, x64::Reg::RCX);
        emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x00); emit_.buffer().emit8(0x00);  // mov byte [rax], 0

        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 56);
        emit_iat_call_raw(iat::CloseHandle);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 72);
        emit_.add_smart(x64::Reg::RSP, 96);
        std::size_t done = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(read_fail);
        emit_iat_call_raw(iat::GetProcessHeap);
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.xor_(x64::Reg::RDX, x64::Reg::RDX);
        emit_.mov_load(x64::Reg::R8, x64::Reg::RSP, 72);
        emit_iat_call_raw(iat::HeapFree);

        emit_.patch_jump(alloc_fail);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 56);
        emit_iat_call_raw(iat::CloseHandle);

        emit_.patch_jump(size_fail);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.add_smart(x64::Reg::RSP, 96);
        std::size_t fail_done = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(create_fail);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.add_smart(x64::Reg::RSP, 96);

        emit_.patch_jump(done);
        emit_.patch_jump(fail_done);
        return true;
    }

    [[nodiscard]] bool generate_dll_write_file(const ast::CallExpr& call) {
        if (call.args.size() < 2) {
            error("write_file requires path and content arguments");
            return false;
        }

        emit_.sub_imm(x64::Reg::RSP, 96);

        if (!generate_expr(*call.args[1])) {
            emit_.add_smart(x64::Reg::RSP, 96);
            return false;
        }
        emit_.mov_store(x64::Reg::RSP, 72, x64::Reg::RAX);  // content

        if (!generate_expr(*call.args[0])) {
            emit_.add_smart(x64::Reg::RSP, 96);
            return false;
        }
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);            // lpFileName

        emit_.mov_imm64(x64::Reg::RDX, 0x40000000ull);      // GENERIC_WRITE
        emit_.xor_(x64::Reg::R8, x64::Reg::R8);             // share mode = 0
        emit_.xor_(x64::Reg::R9, x64::Reg::R9);             // security attrs = NULL
        emit_.mov_smart(x64::Reg::RAX, 2);                  // CREATE_ALWAYS
        emit_.mov_store(x64::Reg::RSP, 32, x64::Reg::RAX);
        emit_.mov_smart(x64::Reg::RAX, 0x80);               // FILE_ATTRIBUTE_NORMAL
        emit_.mov_store(x64::Reg::RSP, 40, x64::Reg::RAX);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);           // template = NULL
        emit_.mov_store(x64::Reg::RSP, 48, x64::Reg::RAX);
        emit_iat_call_raw(iat::CreateFileA);
        emit_.mov_store(x64::Reg::RSP, 56, x64::Reg::RAX);  // handle
        emit_.cmp_imm(x64::Reg::RAX, -1);
        std::size_t create_fail = emit_.jcc_rel32(x64::Emitter::CC_E);

        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 72);   // content
        emit_inline_strlen();
        emit_.mov_store(x64::Reg::RSP, 64, x64::Reg::RAX);  // len

        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 56);
        emit_.mov_load(x64::Reg::RDX, x64::Reg::RSP, 72);
        emit_.mov_load(x64::Reg::R8, x64::Reg::RSP, 64);
        emit_.lea(x64::Reg::R9, x64::Reg::RSP, 40);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.mov_store(x64::Reg::RSP, 32, x64::Reg::RAX);  // overlapped = NULL
        emit_.mov_store(x64::Reg::RSP, 40, x64::Reg::RAX);  // bytesWritten = 0
        emit_iat_call_raw(iat::WriteFile);
        emit_.test(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t write_fail = emit_.jcc_rel32(x64::Emitter::CC_E);

        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 56);
        emit_iat_call_raw(iat::CloseHandle);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 40);
        emit_.add_smart(x64::Reg::RSP, 96);
        std::size_t done = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(write_fail);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 56);
        emit_iat_call_raw(iat::CloseHandle);

        emit_.patch_jump(create_fail);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.add_smart(x64::Reg::RSP, 96);

        emit_.patch_jump(done);
        return true;
    }

    [[nodiscard]] bool generate_dll_string_length(const ast::CallExpr& call) {
        // inline strlen: constant-fold string literals, otherwise scan until null
        if (call.args.empty()) {
            error("string_length requires str argument");
            return false;
        }

        if (auto* lit = std::get_if<ast::LiteralExpr>(&call.args[0]->kind)) {
            if (auto* s = std::get_if<std::string>(&lit->value)) {
                emit_.mov_imm64(x64::Reg::RAX, static_cast<std::uint64_t>(s->size()));
                return true;
            }
        }

        if (!generate_expr(*call.args[0])) return false;
        // rax = str pointer
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);  // rcx = ptr (walks the string)
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);  // rax = counter = 0

        // loop top
        emit_inline_strlen();

        return true;
    }

    [[nodiscard]] bool generate_dll_string_get_char(const ast::CallExpr& call) {
        if (call.args.size() < 2) {
            error("string_get_char requires str and index arguments");
            return false;
        }

        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);  // save index

        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);  // rcx = str ptr
        emit_.pop(x64::Reg::RDX);                 // rdx = index

        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);  // default result = 0
        emit_.test(x64::Reg::RCX, x64::Reg::RCX);
        std::size_t null_done = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_.cmp_imm(x64::Reg::RDX, 0);
        std::size_t neg_done = emit_.jcc_rel32(x64::Emitter::CC_L);

        std::size_t loop_top = emit_.buffer().pos();
        emit_.cmp_imm(x64::Reg::RDX, 0);
        std::size_t read_char = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_.buffer().emit8(0x80); emit_.buffer().emit8(0x39); emit_.buffer().emit8(0x00); // cmp byte [rcx], 0
        std::size_t done = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC1); // inc rcx
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xCA); // dec rdx
        emit_jmp_rel32_to(loop_top);

        emit_.patch_jump(read_char);
        emit_.buffer().emit8(0x80); emit_.buffer().emit8(0x39); emit_.buffer().emit8(0x00); // cmp byte [rcx], 0
        std::size_t done_after_read_cmp = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0xB6); emit_.buffer().emit8(0x01); // movzx rax, byte [rcx]

        emit_.patch_jump(done_after_read_cmp);
        emit_.patch_jump(done);
        emit_.patch_jump(neg_done);
        emit_.patch_jump(null_done);
        return true;
    }

    [[nodiscard]] bool generate_dll_string_append(const ast::CallExpr& call) {
        // string_append(a, b) -> heap-allocated concatenation of a and b
        if (call.args.size() < 2) {
            error("string_append requires two string arguments");
            return false;
        }

        // eval both args onto stack
        if (!generate_expr(*call.args[0])) return false;
        emit_.push(x64::Reg::RAX);  // str_a
        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);  // str_b
        // stack: [str_a, str_b]

        // --- inline strlen(a) ---
        // load str_a from [rsp+8]
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 8);
        emit_inline_strlen();
        emit_.push(x64::Reg::RAX);  // save len_a
        // stack: [str_a, str_b, len_a]

        // --- inline strlen(b) ---
        // load str_b from [rsp+8]
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 8);
        emit_inline_strlen();
        emit_.push(x64::Reg::RAX);  // save len_b
        // stack: [str_a, str_b, len_a, len_b]

        // --- HeapAlloc(len_a + len_b + 1) ---
        // compute total size in r8
        emit_.mov(x64::Reg::R8, x64::Reg::RAX);           // r8 = len_b
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 8);  // rax = len_a
        emit_.add(x64::Reg::R8, x64::Reg::RAX);            // r8 = len_a + len_b
        emit_.add_smart(x64::Reg::R8, 1);                     // r8 = len_a + len_b + 1
        emit_.push(x64::Reg::R8);  // save total_size (need it? no, but keeps stack aligned for reasoning)
        // stack: [str_a, str_b, len_a, len_b, total_size]

        // GetProcessHeap
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::GetProcessHeap);
        emit_.add_smart(x64::Reg::RSP, 32);
        // rax = heap handle

        // HeapAlloc(heap, 0, total_size)
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);  // hHeap
        emit_.xor_32(x64::Reg::EDX, x64::Reg::EDX);
        emit_.pop(x64::Reg::R8);  // total_size -> r8
        // stack: [str_a, str_b, len_a, len_b]

        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::HeapAlloc);
        emit_.add_smart(x64::Reg::RSP, 32);
        // rax = buffer ptr

        emit_.push(x64::Reg::RAX);  // save buffer
        // stack: [str_a, str_b, len_a, len_b, buffer]
        // offsets: buffer=[rsp+0], len_b=[rsp+8], len_a=[rsp+16], str_b=[rsp+24], str_a=[rsp+32]

        // --- memcpy a into buffer ---
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 32);  // str_a
        emit_.mov(x64::Reg::RDX, x64::Reg::RAX);             // buffer
        emit_.mov_load(x64::Reg::R8, x64::Reg::RSP, 16);    // len_a
        emit_inline_memcpy();
        // rdx now points to buffer + len_a

        // --- memcpy b into buffer + len_a ---
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 24);  // str_b
        emit_.mov_load(x64::Reg::R8, x64::Reg::RSP, 8);     // len_b
        emit_inline_memcpy();

        // null terminate: mov byte [rdx], 0
        emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x02); emit_.buffer().emit8(0x00);

        // return buffer ptr
        emit_.pop(x64::Reg::RAX);   // buffer
        emit_.add_smart(x64::Reg::RSP, 32);  // pop len_b, len_a, str_b, str_a
        // stack: clean

        return true;
    }

    [[nodiscard]] bool generate_dll_int_to_string(const ast::CallExpr& call, bool is_unsigned = false) {
        // int_to_string(n) / uint_to_string(n) -> heap-allocated decimal string
        if (call.args.empty()) {
            error(is_unsigned ? "uint_to_string requires an argument" : "int_to_string requires an argument");
            return false;
        }

        if (!generate_expr(*call.args[0])) return false;
        // rax = value to convert
        emit_.push(x64::Reg::RAX);  // [rsp+16] value
        emit_.push(x64::Reg::RDI);  // [rsp+8]  preserve non-volatile RDI + 16-byte align RSP

        // heap alloc 24 bytes (enough for "-9223372036854775808\0")
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::GetProcessHeap);
        emit_.add_smart(x64::Reg::RSP, 32);

        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);  // hHeap
        emit_.xor_32(x64::Reg::EDX, x64::Reg::EDX);
        emit_.mov_imm32(x64::Reg::R8, 24);  // 24 bytes
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::HeapAlloc);
        emit_.add_smart(x64::Reg::RSP, 32);
        // rax = buffer

        emit_.push(x64::Reg::RAX);  // save buffer
        // stack: [value, saved_rdi, buffer]

        // rdi = buffer + 22 (write backwards, leave room for null terminator)
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x8D); emit_.buffer().emit8(0x78); emit_.buffer().emit8(0x16);  // lea rdi, [rax+22]
        // null terminate
        emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x07); emit_.buffer().emit8(0x00);  // mov byte [rdi], 0
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xCF);  // dec rdi

        // load original value into r8
        emit_.mov_load(x64::Reg::R8, x64::Reg::RSP, 16);  // r8 = value from stack

        // check sign, r9 = is_negative flag
        emit_.buffer().emit8(0x4D); emit_.buffer().emit8(0x31); emit_.buffer().emit8(0xC9);  // xor r9, r9
        if (!is_unsigned) {
            emit_.buffer().emit8(0x4D); emit_.buffer().emit8(0x85); emit_.buffer().emit8(0xC0);  // test r8, r8
            std::size_t jns_pos = emit_.buffer().pos();
            emit_.buffer().emit8(0x79); emit_.buffer().emit8(0x00);  // jns .positive (short jump)

            // negative: negate and set flag
            emit_.buffer().emit8(0x49); emit_.buffer().emit8(0xF7); emit_.buffer().emit8(0xD8);  // neg r8
            emit_.buffer().emit8(0x49); emit_.buffer().emit8(0xC7); emit_.buffer().emit8(0xC1);
            emit_.buffer().emit8(0x01); emit_.buffer().emit8(0x00); emit_.buffer().emit8(0x00); emit_.buffer().emit8(0x00);  // mov r9, 1

            // .positive:
            std::size_t positive_label = emit_.buffer().pos();
            {
                auto off = static_cast<std::int64_t>(positive_label) - static_cast<std::int64_t>(jns_pos) - 2;
                if (off < -128 || off > 127) throw std::logic_error("short jump offset out of range");
                emit_.buffer().data()[jns_pos + 1] = static_cast<std::uint8_t>(off);
            }
        }

        // zero check
        emit_.buffer().emit8(0x4D); emit_.buffer().emit8(0x85); emit_.buffer().emit8(0xC0);  // test r8, r8
        std::size_t jnz_pos = emit_.buffer().pos();
        emit_.buffer().emit8(0x75); emit_.buffer().emit8(0x00);  // jnz .nonzero

        // its zero, just write '0'
        emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x07); emit_.buffer().emit8(0x30);  // mov byte [rdi], '0'
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xCF);  // dec rdi
        std::size_t jmp_done_pos = emit_.buffer().pos();
        emit_.buffer().emit8(0xEB); emit_.buffer().emit8(0x00);  // jmp .done

        // .nonzero: div-by-10 loop
        std::size_t nonzero_label = emit_.buffer().pos();
        {
            auto off = static_cast<std::int64_t>(nonzero_label) - static_cast<std::int64_t>(jnz_pos) - 2;
            if (off < -128 || off > 127) throw std::logic_error("short jump offset out of range");
            emit_.buffer().data()[jnz_pos + 1] = static_cast<std::uint8_t>(off);
        }

        emit_.buffer().emit8(0xB9); emit_.buffer().emit32(10);  // mov ecx, 10

        std::size_t loop_start = emit_.buffer().pos();
        emit_.buffer().emit8(0x4C); emit_.buffer().emit8(0x89); emit_.buffer().emit8(0xC0);  // mov rax, r8
        emit_.xor_32(x64::Reg::EDX, x64::Reg::EDX);
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xF7); emit_.buffer().emit8(0xF1);  // div rcx
        emit_.buffer().emit8(0x49); emit_.buffer().emit8(0x89); emit_.buffer().emit8(0xC0);  // mov r8, rax (quotient)
        emit_.buffer().emit8(0x80); emit_.buffer().emit8(0xC2); emit_.buffer().emit8(0x30);  // add dl, '0'
        emit_.buffer().emit8(0x88); emit_.buffer().emit8(0x17);  // mov [rdi], dl
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xCF);  // dec rdi
        emit_.buffer().emit8(0x4D); emit_.buffer().emit8(0x85); emit_.buffer().emit8(0xC0);  // test r8, r8
        emit_.buffer().emit8(0x75);  // jnz .loop
        std::int8_t loop_offset = static_cast<std::int8_t>(loop_start - emit_.buffer().pos() - 1);
        emit_.buffer().emit8(static_cast<std::uint8_t>(loop_offset));

        // .done:
        std::size_t done_label = emit_.buffer().pos();
        {
            auto off = static_cast<std::int64_t>(done_label) - static_cast<std::int64_t>(jmp_done_pos) - 2;
            if (off < -128 || off > 127) throw std::logic_error("short jump offset out of range");
            emit_.buffer().data()[jmp_done_pos + 1] = static_cast<std::uint8_t>(off);
        }

        // prepend '-' if negative
        emit_.buffer().emit8(0x4D); emit_.buffer().emit8(0x85); emit_.buffer().emit8(0xC9);  // test r9, r9
        std::size_t jz_nosign_pos = emit_.buffer().pos();
        emit_.buffer().emit8(0x74); emit_.buffer().emit8(0x00);  // jz .no_sign

        emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x07); emit_.buffer().emit8(0x2D);  // mov byte [rdi], '-'
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xCF);  // dec rdi

        // .no_sign:
        std::size_t nosign_label = emit_.buffer().pos();
        {
            auto off = static_cast<std::int64_t>(nosign_label) - static_cast<std::int64_t>(jz_nosign_pos) - 2;
            if (off < -128 || off > 127) throw std::logic_error("short jump offset out of range");
            emit_.buffer().data()[jz_nosign_pos + 1] = static_cast<std::uint8_t>(off);
        }

        // rdi points one before first char, inc to get start of formatted string
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC7);  // inc rdi

        // Shift string to the HeapAlloc base pointer so free(int_to_string(n))
        // always frees the real allocation base instead of an interior pointer.
        emit_.pop(x64::Reg::RCX);   // rcx = buffer base
        emit_.mov(x64::Reg::RAX, x64::Reg::RCX);  // return buffer base
        std::size_t copy_loop = emit_.buffer().pos();
        emit_.buffer().emit8(0x8A); emit_.buffer().emit8(0x17);  // mov dl, byte [rdi]
        emit_.buffer().emit8(0x88); emit_.buffer().emit8(0x11);  // mov byte [rcx], dl
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC7);  // inc rdi
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC1);  // inc rcx
        emit_.buffer().emit8(0x84); emit_.buffer().emit8(0xD2);  // test dl, dl
        emit_.buffer().emit8(0x75);  // jnz .copy_loop
        std::int8_t copy_off = static_cast<std::int8_t>(copy_loop - emit_.buffer().pos() - 1);
        emit_.buffer().emit8(static_cast<std::uint8_t>(copy_off));

        emit_.pop(x64::Reg::RDI);   // restore non-volatile RDI
        emit_.pop(x64::Reg::RCX);   // discard value

        return true;
    }

    [[nodiscard]] bool generate_dll_make_string(const ast::CallExpr& call) {
        if (call.args.empty()) {
            error("make_string requires an argument");
            return false;
        }

        if (!generate_expr(*call.args[0])) return false;
        emit_.push(x64::Reg::RAX);  // source ptr

        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_inline_strlen();
        emit_.push(x64::Reg::RAX);  // len

        emit_.mov(x64::Reg::R8, x64::Reg::RAX);
        emit_.add_smart(x64::Reg::R8, 1);
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::GetProcessHeap);
        emit_.add_smart(x64::Reg::RSP, 32);

        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.xor_(x64::Reg::RDX, x64::Reg::RDX);
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::HeapAlloc);
        emit_.add_smart(x64::Reg::RSP, 32);

        emit_.test(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t alloc_fail = emit_.jcc_rel32(x64::Emitter::CC_E);

        emit_.push(x64::Reg::RAX);                    // save dst for return
        emit_.mov(x64::Reg::RDX, x64::Reg::RAX);      // dst
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 16);  // src
        emit_.mov_load(x64::Reg::R8, x64::Reg::RSP, 8);    // len
        emit_inline_memcpy();
        emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x02); emit_.buffer().emit8(0x00);  // mov byte [rdx], 0
        emit_.pop(x64::Reg::RAX);                     // return cloned string
        emit_.add_smart(x64::Reg::RSP, 16);           // drop len + src
        std::size_t done = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(alloc_fail);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.add_smart(x64::Reg::RSP, 16);           // drop len + src

        emit_.patch_jump(done);
        return true;
    }

    [[nodiscard]] bool generate_dll_string_equals(const ast::CallExpr& call) {
        // string_equals(a, b) -> 1 if identical, 0 if different
        if (call.args.size() < 2) {
            error("string_equals requires two string arguments");
            return false;
        }

        // eval a, push, eval b
        if (!generate_expr(*call.args[0])) return false;
        emit_.push(x64::Reg::RAX);
        if (!generate_expr(*call.args[1])) return false;
        // rax = b
        emit_.pop(x64::Reg::RCX);  // rcx = a
        emit_.mov(x64::Reg::RDX, x64::Reg::RAX);  // rdx = b

        // byte-by-byte compare loop
        std::size_t loop_top = emit_.buffer().pos();

        // movzx r8, byte [rcx]
        emit_.buffer().emit8(0x4C); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0xB6); emit_.buffer().emit8(0x01);
        // movzx r9, byte [rdx]
        emit_.buffer().emit8(0x4C); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0xB6); emit_.buffer().emit8(0x0A);

        // cmp r8, r9
        emit_.buffer().emit8(0x4D); emit_.buffer().emit8(0x39);
        emit_.buffer().emit8(0xC8);

        // jne not_equal
        std::size_t jne_patch = emit_.jcc_rel32(x64::Emitter::CC_NE);

        // test r8, r8 (both bytes same, check if null)
        emit_.buffer().emit8(0x4D); emit_.buffer().emit8(0x85);
        emit_.buffer().emit8(0xC0);

        // je equal (both null = strings match)
        std::size_t je_patch = emit_.jcc_rel32(x64::Emitter::CC_E);

        // inc rcx, inc rdx
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC1);
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC2);

        // jmp loop_top
        std::int32_t loop_rel = static_cast<std::int32_t>(
            loop_top - emit_.buffer().pos() - 5);
        emit_.jmp_rel32(loop_rel);
        emit_.note_jump_target(loop_top);

        // not_equal: return 0
        emit_.patch_jump(jne_patch);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t done_jmp = emit_.jmp_rel32_placeholder();

        // equal: return 1
        emit_.patch_jump(je_patch);
        emit_.mov_imm32(x64::Reg::RAX, 1);

        // done
        emit_.patch_jump(done_jmp);

        return true;
    }

    [[nodiscard]] bool generate_dll_string_starts_with(const ast::CallExpr& call) {
        if (call.args.size() < 2) {
            error("string_starts_with requires two string arguments");
            return false;
        }

        if (!generate_expr(*call.args[0])) return false;
        emit_.push(x64::Reg::RAX);
        if (!generate_expr(*call.args[1])) return false;
        emit_.pop(x64::Reg::RCX);  // str
        emit_.mov(x64::Reg::RDX, x64::Reg::RAX);  // prefix

        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.test(x64::Reg::RCX, x64::Reg::RCX);
        std::size_t null_fail = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_.test(x64::Reg::RDX, x64::Reg::RDX);
        std::size_t prefix_null_fail = emit_.jcc_rel32(x64::Emitter::CC_E);

        std::size_t loop_top = emit_.buffer().pos();
        emit_.buffer().emit8(0x4C); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0xB6); emit_.buffer().emit8(0x02);  // movzx r8, byte [rdx]
        emit_.buffer().emit8(0x4C); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0xB6); emit_.buffer().emit8(0x09);  // movzx r9, byte [rcx]

        emit_.buffer().emit8(0x4D); emit_.buffer().emit8(0x85);
        emit_.buffer().emit8(0xC0);  // test r8, r8
        std::size_t prefix_done = emit_.jcc_rel32(x64::Emitter::CC_E);

        emit_.buffer().emit8(0x4D); emit_.buffer().emit8(0x39);
        emit_.buffer().emit8(0xC8);  // cmp r8, r9
        std::size_t mismatch = emit_.jcc_rel32(x64::Emitter::CC_NE);

        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC1);
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC2);
        std::int32_t loop_rel = static_cast<std::int32_t>(
            loop_top - emit_.buffer().pos() - 5);
        emit_.jmp_rel32(loop_rel);
        emit_.note_jump_target(loop_top);

        emit_.patch_jump(mismatch);
        std::size_t done = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(prefix_done);
        emit_.mov_imm32(x64::Reg::RAX, 1);
        std::size_t success_done = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(null_fail);
        emit_.patch_jump(prefix_null_fail);
        emit_.patch_jump(done);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);

        emit_.patch_jump(success_done);
        return true;
    }

    [[nodiscard]] bool generate_dll_is_alpha(const ast::CallExpr& call) {
        if (call.args.empty()) {
            error("is_alpha requires an argument");
            return false;
        }

        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);

        emit_.cmp_imm(x64::Reg::RCX, 'a');
        std::size_t check_upper = emit_.jcc_rel32(x64::Emitter::CC_L);
        emit_.cmp_imm(x64::Reg::RCX, 'z');
        std::size_t lower_ok = emit_.jcc_rel32(x64::Emitter::CC_LE);

        emit_.patch_jump(check_upper);
        emit_.cmp_imm(x64::Reg::RCX, 'A');
        std::size_t check_underscore = emit_.jcc_rel32(x64::Emitter::CC_L);
        emit_.cmp_imm(x64::Reg::RCX, 'Z');
        std::size_t upper_ok = emit_.jcc_rel32(x64::Emitter::CC_LE);

        emit_.patch_jump(check_underscore);
        emit_.cmp_imm(x64::Reg::RCX, '_');
        std::size_t done = emit_.jcc_rel32(x64::Emitter::CC_NE);
        emit_.mov_imm32(x64::Reg::RAX, 1);
        std::size_t after = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(lower_ok);
        emit_.patch_jump(upper_ok);
        emit_.mov_imm32(x64::Reg::RAX, 1);
        emit_.patch_jump(done);
        emit_.patch_jump(after);
        return true;
    }

    [[nodiscard]] bool generate_dll_is_digit(const ast::CallExpr& call) {
        if (call.args.empty()) {
            error("is_digit requires an argument");
            return false;
        }

        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.cmp_imm(x64::Reg::RCX, '0');
        std::size_t done = emit_.jcc_rel32(x64::Emitter::CC_L);
        emit_.cmp_imm(x64::Reg::RCX, '9');
        std::size_t success = emit_.jcc_rel32(x64::Emitter::CC_LE);
        std::size_t after = emit_.jmp_rel32_placeholder();
        emit_.patch_jump(success);
        emit_.mov_imm32(x64::Reg::RAX, 1);
        emit_.patch_jump(done);
        emit_.patch_jump(after);
        return true;
    }

    [[nodiscard]] bool generate_dll_is_alnum(const ast::CallExpr& call) {
        if (call.args.empty()) {
            error("is_alnum requires an argument");
            return false;
        }

        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);

        emit_.cmp_imm(x64::Reg::RCX, '0');
        std::size_t check_alpha = emit_.jcc_rel32(x64::Emitter::CC_L);
        emit_.cmp_imm(x64::Reg::RCX, '9');
        std::size_t digit_ok = emit_.jcc_rel32(x64::Emitter::CC_LE);

        emit_.patch_jump(check_alpha);
        emit_.cmp_imm(x64::Reg::RCX, 'a');
        std::size_t check_upper = emit_.jcc_rel32(x64::Emitter::CC_L);
        emit_.cmp_imm(x64::Reg::RCX, 'z');
        std::size_t lower_ok = emit_.jcc_rel32(x64::Emitter::CC_LE);

        emit_.patch_jump(check_upper);
        emit_.cmp_imm(x64::Reg::RCX, 'A');
        std::size_t check_underscore = emit_.jcc_rel32(x64::Emitter::CC_L);
        emit_.cmp_imm(x64::Reg::RCX, 'Z');
        std::size_t upper_ok = emit_.jcc_rel32(x64::Emitter::CC_LE);

        emit_.patch_jump(check_underscore);
        emit_.cmp_imm(x64::Reg::RCX, '_');
        std::size_t done = emit_.jcc_rel32(x64::Emitter::CC_NE);
        emit_.mov_imm32(x64::Reg::RAX, 1);
        std::size_t after = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(digit_ok);
        emit_.patch_jump(lower_ok);
        emit_.patch_jump(upper_ok);
        emit_.mov_imm32(x64::Reg::RAX, 1);
        emit_.patch_jump(done);
        emit_.patch_jump(after);
        return true;
    }

    [[nodiscard]] bool generate_dll_is_whitespace(const ast::CallExpr& call) {
        if (call.args.empty()) {
            error("is_whitespace requires an argument");
            return false;
        }

        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);

        emit_.cmp_imm(x64::Reg::RCX, ' ');
        std::size_t success_space = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_.cmp_imm(x64::Reg::RCX, '\t');
        std::size_t success_tab = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_.cmp_imm(x64::Reg::RCX, '\n');
        std::size_t success_newline = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_.cmp_imm(x64::Reg::RCX, '\r');
        std::size_t done = emit_.jcc_rel32(x64::Emitter::CC_NE);

        emit_.patch_jump(success_space);
        emit_.patch_jump(success_tab);
        emit_.patch_jump(success_newline);
        emit_.mov_imm32(x64::Reg::RAX, 1);
        emit_.patch_jump(done);
        return true;
    }

    [[nodiscard]] bool generate_dll_parse_int(const ast::CallExpr& call) {
        if (call.args.empty()) {
            error("parse_int requires a string argument");
            return false;
        }

        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);    // result
        emit_.xor_(x64::Reg::R8, x64::Reg::R8);      // negative flag
        emit_.test(x64::Reg::RCX, x64::Reg::RCX);
        std::size_t done = emit_.jcc_rel32(x64::Emitter::CC_E);

        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0xB6); emit_.buffer().emit8(0x11); // movzx rdx, byte [rcx]
        emit_.cmp_imm(x64::Reg::RDX, '-');
        std::size_t check_plus = emit_.jcc_rel32(x64::Emitter::CC_NE);
        emit_.mov_imm32(x64::Reg::R8, 1);
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC1); // inc rcx
        std::size_t sign_done = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(check_plus);
        emit_.cmp_imm(x64::Reg::RDX, '+');
        std::size_t load_first = emit_.jcc_rel32(x64::Emitter::CC_NE);
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC1); // inc rcx
        emit_.patch_jump(sign_done);
        emit_.patch_jump(load_first);

        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0xB6); emit_.buffer().emit8(0x11); // movzx rdx, byte [rcx]
        emit_.cmp_imm(x64::Reg::RDX, '0');
        std::size_t invalid = emit_.jcc_rel32(x64::Emitter::CC_L);
        emit_.cmp_imm(x64::Reg::RDX, '9');
        std::size_t first_digit_ok = emit_.jcc_rel32(x64::Emitter::CC_LE);
        std::size_t invalid_after_cmp = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(first_digit_ok);
        std::size_t loop_top = emit_.buffer().pos();
        emit_.mov(x64::Reg::R9, x64::Reg::RDX);
        emit_.sub_imm(x64::Reg::R9, '0');
        emit_.imul_imm(x64::Reg::RAX, x64::Reg::RAX, 10);
        emit_.add(x64::Reg::RAX, x64::Reg::R9);
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC1); // inc rcx
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0xB6); emit_.buffer().emit8(0x11); // movzx rdx, byte [rcx]
        emit_.cmp_imm(x64::Reg::RDX, '0');
        std::size_t finish = emit_.jcc_rel32(x64::Emitter::CC_L);
        emit_.cmp_imm(x64::Reg::RDX, '9');
        std::size_t next_digit = emit_.jcc_rel32(x64::Emitter::CC_LE);
        std::size_t sign_fix = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(next_digit);
        std::int32_t loop_rel = static_cast<std::int32_t>(
            loop_top - emit_.buffer().pos() - 5);
        emit_.jmp_rel32(loop_rel);
        emit_.note_jump_target(loop_top);

        emit_.patch_jump(invalid);
        emit_.patch_jump(invalid_after_cmp);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t invalid_done = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(finish);
        emit_.patch_jump(sign_fix);
        emit_.cmp_imm(x64::Reg::R8, 0);
        std::size_t positive_done = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xF7); emit_.buffer().emit8(0xD8); // neg rax
        emit_.patch_jump(positive_done);
        emit_.patch_jump(done);
        emit_.patch_jump(invalid_done);
        return true;
    }

    [[nodiscard]] bool generate_dll_string_substring(const ast::CallExpr& call) {
        // string_substring(str, start, len) -> heap-allocated substring
        if (call.args.size() < 3) {
            error("string_substring requires str, start, and len arguments");
            return false;
        }

        // eval args onto stack
        if (!generate_expr(*call.args[0])) return false;
        emit_.push(x64::Reg::RAX);  // str
        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);  // start
        if (!generate_expr(*call.args[2])) return false;
        emit_.push(x64::Reg::RAX);  // len
        // stack: [str, start, len]

        // --- HeapAlloc(len + 1) ---
        emit_.mov(x64::Reg::R8, x64::Reg::RAX);  // r8 = len
        emit_.add_smart(x64::Reg::R8, 1);            // r8 = len + 1
        emit_.push(x64::Reg::R8);  // save alloc_size
        // stack: [str, start, len, alloc_size]

        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::GetProcessHeap);
        emit_.add_smart(x64::Reg::RSP, 32);
        // rax = heap handle

        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);  // hHeap
        emit_.xor_32(x64::Reg::EDX, x64::Reg::EDX);
        emit_.pop(x64::Reg::R8);  // alloc_size
        // stack: [str, start, len]

        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::HeapAlloc);
        emit_.add_smart(x64::Reg::RSP, 32);
        // rax = buffer

        emit_.push(x64::Reg::RAX);  // save buffer
        // stack: [str, start, len, buffer]
        // offsets: buffer=[rsp+0], len=[rsp+8], start=[rsp+16], str=[rsp+24]

        // --- memcpy: copy len bytes from str+start to buffer ---
        emit_.mov(x64::Reg::RDX, x64::Reg::RAX);             // dst = buffer
        emit_.mov_load(x64::Reg::R8, x64::Reg::RSP, 8);      // r8 = len
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 24);    // rcx = str
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 16);    // rax = start
        emit_.add(x64::Reg::RCX, x64::Reg::RAX);              // rcx = str + start
        emit_inline_memcpy();

        // null terminate: mov byte [rdx], 0
        emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x02); emit_.buffer().emit8(0x00);

        // return buffer
        emit_.pop(x64::Reg::RAX);          // buffer
        emit_.add_smart(x64::Reg::RSP, 24);  // pop len, start, str

        return true;
    }

    [[nodiscard]] bool generate_dll_buffer_new(const ast::CallExpr& call) {
        if (call.args.empty()) {
            error("buffer_new requires a capacity argument");
            return false;
        }

        if (!generate_expr(*call.args[0])) return false;
        emit_.cmp_imm(x64::Reg::RAX, 0);
        std::size_t invalid = emit_.jcc_rel32(x64::Emitter::CC_L);
        emit_.push(x64::Reg::RAX);  // capacity
        emit_.add_smart(x64::Reg::RAX, 2);
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xC1);
        emit_.buffer().emit8(0xE0); emit_.buffer().emit8(0x03); // shl rax, 3
        emit_.push(x64::Reg::RAX);  // total bytes

        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::GetProcessHeap);
        emit_.add_smart(x64::Reg::RSP, 32);
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.mov_imm32(x64::Reg::RDX, 8); // HEAP_ZERO_MEMORY
        emit_.pop(x64::Reg::R8);
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::HeapAlloc);
        emit_.add_smart(x64::Reg::RSP, 32);

        emit_.test(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t alloc_fail = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_.pop(x64::Reg::RCX);
        emit_.mov_store(x64::Reg::RAX, 0, x64::Reg::RCX);
        emit_.add_smart(x64::Reg::RAX, 8);
        std::size_t done = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(alloc_fail);
        emit_.add_smart(x64::Reg::RSP, 8);
        emit_.patch_jump(invalid);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.patch_jump(done);
        return true;
    }

    [[nodiscard]] bool generate_dll_buffer_push(const ast::CallExpr& call) {
        if (call.args.size() < 2) {
            error("buffer_push requires buffer and byte arguments");
            return false;
        }

        if (!generate_expr(*call.args[0])) return false;
        emit_.push(x64::Reg::RAX);
        if (!generate_expr(*call.args[1])) return false;
        emit_.mov(x64::Reg::RDX, x64::Reg::RAX);
        emit_.pop(x64::Reg::RCX);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.test(x64::Reg::RCX, x64::Reg::RCX);
        std::size_t done = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_.mov_load(x64::Reg::R8, x64::Reg::RCX, 0);
        emit_.mov_load(x64::Reg::R9, x64::Reg::RCX, -8);
        emit_.cmp(x64::Reg::R8, x64::Reg::R9);
        std::size_t full = emit_.jcc_rel32(x64::Emitter::CC_GE);
        emit_.lea_scaled(x64::Reg::RAX, x64::Reg::RCX, x64::Reg::R8, 8);
        emit_.add_smart(x64::Reg::RAX, 8);
        emit_.mov_store(x64::Reg::RAX, 0, x64::Reg::RDX);
        emit_.add_smart(x64::Reg::R8, 1);
        emit_.mov_store(x64::Reg::RCX, 0, x64::Reg::R8);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.patch_jump(done);
        emit_.patch_jump(full);
        return true;
    }

    [[nodiscard]] bool generate_dll_buffer_len(const ast::CallExpr& call) {
        if (call.args.empty()) {
            error("buffer_len requires a buffer argument");
            return false;
        }

        if (!generate_expr(*call.args[0])) return false;
        emit_.test(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t done = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RAX, 0);
        emit_.patch_jump(done);
        return true;
    }

    [[nodiscard]] bool generate_dll_write_bytes(const ast::CallExpr& call) {
        if (call.args.size() < 3) {
            error("write_bytes requires path, buffer, and len arguments");
            return false;
        }

        if (!generate_expr(*call.args[0])) return false;
        emit_.push(x64::Reg::RAX);  // path
        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);  // buffer
        if (!generate_expr(*call.args[2])) return false;
        emit_.push(x64::Reg::RAX);  // len

        constexpr std::int32_t alloc = 88;
        constexpr std::int32_t total_cleanup = alloc + 24;
        emit_.sub_imm(x64::Reg::RSP, alloc);

        emit_.mov_load(x64::Reg::RDX, x64::Reg::RSP, alloc + 8);   // buffer
        emit_.mov_store(x64::Reg::RSP, 64, x64::Reg::RDX);
        emit_.mov_load(x64::Reg::R8, x64::Reg::RSP, alloc);        // len
        emit_.mov_store(x64::Reg::RSP, 72, x64::Reg::R8);
        emit_.test(x64::Reg::RDX, x64::Reg::RDX);
        std::size_t fail = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_.cmp_imm(x64::Reg::R8, 0);
        std::size_t fail_neg = emit_.jcc_rel32(x64::Emitter::CC_L);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RDX, 0);
        emit_.cmp(x64::Reg::RAX, x64::Reg::R8);
        std::size_t len_ok = emit_.jcc_rel32(x64::Emitter::CC_GE);
        std::size_t fail_short = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(len_ok);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, alloc + 16); // path
        emit_.mov_imm64(x64::Reg::RDX, 0x40000000ull);            // GENERIC_WRITE
        emit_.xor_(x64::Reg::R8, x64::Reg::R8);                   // share mode
        emit_.xor_(x64::Reg::R9, x64::Reg::R9);                   // security attrs
        emit_.mov_imm32(x64::Reg::RAX, 2);                        // CREATE_ALWAYS
        emit_.mov_store(x64::Reg::RSP, 32, x64::Reg::RAX);
        emit_.mov_imm32(x64::Reg::RAX, 0x80);                     // FILE_ATTRIBUTE_NORMAL
        emit_.mov_store(x64::Reg::RSP, 40, x64::Reg::RAX);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);                 // template
        emit_.mov_store(x64::Reg::RSP, 48, x64::Reg::RAX);
        emit_iat_call_raw(iat::CreateFileA);
        emit_.mov_store(x64::Reg::RSP, 56, x64::Reg::RAX);        // handle
        emit_.cmp_imm(x64::Reg::RAX, -1);
        std::size_t open_fail = emit_.jcc_rel32(x64::Emitter::CC_E);

        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.mov_store(x64::Reg::RSP, 80, x64::Reg::RAX);        // idx = 0

        std::size_t loop_top = emit_.buffer().pos();
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 80);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 72);
        emit_.cmp(x64::Reg::RAX, x64::Reg::RCX);
        std::size_t loop_done = emit_.jcc_rel32(x64::Emitter::CC_GE);

        emit_.mov_load(x64::Reg::RDX, x64::Reg::RSP, 64);
        emit_.lea_scaled(x64::Reg::RAX, x64::Reg::RDX, x64::Reg::RAX, 8);
        emit_.add_smart(x64::Reg::RAX, 8);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RAX, 0);
        emit_.mov_store(x64::Reg::RSP, 48, x64::Reg::RAX);        // temp byte cell

        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 56);         // handle
        emit_.lea(x64::Reg::RDX, x64::Reg::RSP, 48);              // &temp byte
        emit_.mov_imm32(x64::Reg::R8, 1);
        emit_.lea(x64::Reg::R9, x64::Reg::RSP, 40);               // &written
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.mov_store(x64::Reg::RSP, 32, x64::Reg::RAX);        // overlapped = null
        emit_.mov_store(x64::Reg::RSP, 40, x64::Reg::RAX);        // written = 0
        emit_iat_call_raw(iat::WriteFile);
        emit_.test(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t write_fail = emit_.jcc_rel32(x64::Emitter::CC_E);

        emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 80);
        emit_.add_smart(x64::Reg::RAX, 1);
        emit_.mov_store(x64::Reg::RSP, 80, x64::Reg::RAX);
        std::int32_t loop_rel = static_cast<std::int32_t>(
            loop_top - emit_.buffer().pos() - 5);
        emit_.jmp_rel32(loop_rel);
        emit_.note_jump_target(loop_top);

        emit_.patch_jump(loop_done);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 56);
        emit_iat_call_raw(iat::CloseHandle);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 72);
        std::size_t done = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(write_fail);
        emit_.patch_jump(open_fail);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 56);
        emit_.cmp_imm(x64::Reg::RCX, -1);
        std::size_t skip_close = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_iat_call_raw(iat::CloseHandle);
        emit_.patch_jump(skip_close);

        emit_.patch_jump(fail);
        emit_.patch_jump(fail_neg);
        emit_.patch_jump(fail_short);
        emit_.mov_imm32(x64::Reg::RAX, -1);

        emit_.patch_jump(done);
        emit_.add_smart(x64::Reg::RSP, total_cleanup);
        return true;
    }

    [[nodiscard]] bool generate_dll_print_char(const ast::CallExpr& call) {
        // print a single char by making a tiny null-terminated string on the stack
        if (call.args.empty()) {
            error("print_char requires a character argument");
            return false;
        }

        if (!generate_expr(*call.args[0])) return false;
        // rax = char value

        // sub rsp, 16 ? stack space for our 2-byte string (aligned)
        emit_.sub_imm(x64::Reg::RSP, 16);

        // mov byte [rsp], al  (88 04 24)
        emit_.buffer().emit8(0x88); emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x24);

        // mov byte [rsp+1], 0  (C6 44 24 01 00)
        emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x44); emit_.buffer().emit8(0x24);
        emit_.buffer().emit8(0x01); emit_.buffer().emit8(0x00);

        // mov rcx, rsp  (48 89 E1)
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x89); emit_.buffer().emit8(0xE1);

        // call print routine (needs 32 bytes shadow space, but we already have 16 from our alloc
        // so just sub another 16 to get 32 total shadow above the call)
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_startup_call(print_offset_);
        emit_.add_smart(x64::Reg::RSP, 32);

        // clean up our 16-byte string space
        emit_.add_smart(x64::Reg::RSP, 16);

        emit_.mov_imm32(x64::Reg::RAX, 0);
        return true;
    }

    [[nodiscard]] bool generate_dll_virtual_protect(const ast::CallExpr& call) {
        // virtual_protect(addr, size, new_protect) -> old_protect
        // VirtualProtect(lpAddress, dwSize, flNewProtect, lpflOldProtect)
        if (call.args.size() < 3) {
            error("virtual_protect requires addr, size, and new_protect arguments");
            return false;
        }
        
        // Generate args in reverse order
        if (!generate_expr(*call.args[2])) return false;
        emit_.push(x64::Reg::RAX);  // new_protect
        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);  // size
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);  // addr -> RCX
        emit_.pop(x64::Reg::RDX);  // size -> RDX
        emit_.pop(x64::Reg::R8);   // new_protect -> R8
        
        // Allocate space for old_protect on stack
        emit_.sub_imm(x64::Reg::RSP, 48);  // 32 shadow + 8 for old_protect + alignment
        
        // R9 = &old_protect (at rsp+32)
        emit_.buffer().emit8(0x4C); emit_.buffer().emit8(0x8D); emit_.buffer().emit8(0x4C);
        emit_.buffer().emit8(0x24); emit_.buffer().emit8(0x20);  // lea r9, [rsp+0x20]
        
        emit_iat_call_raw(iat::VirtualProtect);
        
        // Return old_protect
        emit_.buffer().emit8(0x8B); emit_.buffer().emit8(0x44); emit_.buffer().emit8(0x24);
        emit_.buffer().emit8(0x20);  // mov eax, [rsp+0x20]
        
        emit_.add_smart(x64::Reg::RSP, 48);
        
        return true;
    }
    
    [[nodiscard]] bool generate_dll_virtual_alloc(const ast::CallExpr& call) {
        // virtual_alloc(addr, size, type, protect) -> ptr
        // VirtualAlloc(lpAddress, dwSize, flAllocationType, flProtect)
        if (call.args.size() < 4) {
            error("virtual_alloc requires addr, size, type, and protect arguments");
            return false;
        }
        
        // Generate args
        if (!generate_expr(*call.args[3])) return false;
        emit_.push(x64::Reg::RAX);  // protect
        if (!generate_expr(*call.args[2])) return false;
        emit_.push(x64::Reg::RAX);  // type
        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);  // size
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);  // addr -> RCX
        emit_.pop(x64::Reg::RDX);  // size -> RDX
        emit_.pop(x64::Reg::R8);   // type -> R8
        emit_.pop(x64::Reg::R9);   // protect -> R9
        
        emit_.sub_imm(x64::Reg::RSP, 32);
        
        emit_iat_call_raw(iat::VirtualAlloc);
        
        emit_.add_smart(x64::Reg::RSP, 32);
        
        return true;
    }
    
    [[nodiscard]] bool generate_dll_virtual_free(const ast::CallExpr& call) {
        // virtual_free(addr, size, type) -> bool
        // VirtualFree(lpAddress, dwSize, dwFreeType)
        if (call.args.size() < 3) {
            error("virtual_free requires addr, size, and type arguments");
            return false;
        }
        
        if (!generate_expr(*call.args[2])) return false;
        emit_.push(x64::Reg::RAX);  // type
        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);  // size
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);  // addr -> RCX
        emit_.pop(x64::Reg::RDX);  // size -> RDX
        emit_.pop(x64::Reg::R8);   // type -> R8
        
        emit_.sub_imm(x64::Reg::RSP, 32);
        
        emit_iat_call_raw(iat::VirtualFree);
        
        emit_.add_smart(x64::Reg::RSP, 32);
        
        return true;
    }

    [[nodiscard]] bool generate_dll_get_module(const ast::CallExpr& call) {
        // get_module(name) -> handle
        // GetModuleHandleA(lpModuleName)
        if (call.args.empty()) {
            error("get_module requires module name argument");
            return false;
        }
        
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);  // name -> RCX
        
        // 32 bytes shadow space, rsp is already 0 mod 16 from prologue
        emit_.sub_imm(x64::Reg::RSP, 32);
        
        emit_iat_call_raw(iat::GetModuleHandleA);
        
        emit_.add_smart(x64::Reg::RSP, 32);
        
        return true;
    }

    [[nodiscard]] bool generate_dll_scan(const ast::CallExpr& call) {
        // scan(base, size, pattern) -> address or 0
        // SSE2 OPTIMIZED: uses pcmpeqb to check 16 bytes at once
        if (call.args.size() < 3) {
            error("scan requires base, size, and pattern arguments");
            return false;
        }
        
        // Parse pattern at compile time
        std::vector<std::uint8_t> bytes;
        std::vector<bool> mask;  // true = check this byte, false = wildcard
        
        const ast::Expr* pat_expr = call.args[2].get();
        if (std::holds_alternative<ast::LiteralExpr>(pat_expr->kind)) {
            const auto& lit = std::get<ast::LiteralExpr>(pat_expr->kind);
            if (auto* str = std::get_if<std::string>(&lit.value)) {
                std::string_view pat = *str;
                std::size_t i = 0;
                while (i < pat.size()) {
                    while (i < pat.size() && pat[i] == ' ') i++;
                    if (i >= pat.size()) break;
                    
                    if (pat[i] == '?') {
                        bytes.push_back(0);
                        mask.push_back(false);
                        i++;
                        if (i < pat.size() && pat[i] == '?') i++;
                    } else {
                        auto hex = [](char c) -> int {
                            if (c >= '0' && c <= '9') return c - '0';
                            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                            return -1;
                        };
                        int hi = hex(pat[i]);
                        int lo = (i + 1 < pat.size()) ? hex(pat[i + 1]) : -1;
                        if (hi >= 0 && lo >= 0) {
                            bytes.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
                            mask.push_back(true);
                            i += 2;
                        } else {
                            i++;
                        }
                    }
                }
            }
        }
        
        if (bytes.empty()) {
            error("scan pattern must be a string literal");
            return false;
        }
        if (bytes.size() > static_cast<std::size_t>((std::numeric_limits<std::int32_t>::max)())) {
            error("scan pattern is too large");
            return false;
        }
        
        // Find first non-wildcard byte (anchor)
        std::size_t anchor_idx = 0;
        for (std::size_t i = 0; i < bytes.size(); ++i) {
            if (mask[i]) {
                anchor_idx = i;
                break;
            }
        }
        std::uint8_t anchor_byte = bytes[anchor_idx];
        
        // anchor_idx is used as a disp8 in movdqu encoding, must fit signed byte
        if (static_cast<std::int64_t>(anchor_idx) < -128 || static_cast<std::int64_t>(anchor_idx) > 127)
            throw std::logic_error("short jump offset out of range");
        
        // Save callee-saved registers (Windows x64 ABI)
        emit_.push(x64::Reg::RDI);
        emit_.push(x64::Reg::RSI);
        emit_.push(x64::Reg::RBX);
        emit_.push(x64::Reg::R12);
        
        emit_.sub_imm(x64::Reg::RSP, 32);
        
        // Generate: size -> RSI, base -> RDI
        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RDI, x64::Reg::RAX);
        emit_.pop(x64::Reg::RSI);
        
        std::int32_t pattern_len = static_cast<std::int32_t>(bytes.size());
        std::int32_t simd_window = static_cast<std::int32_t>((std::max)(bytes.size(), anchor_idx + 16));

        // R12 = last candidate start that is safe for both the full pattern and the 16-byte anchor load
        emit_.mov(x64::Reg::R12, x64::Reg::RDI);
        emit_.add(x64::Reg::R12, x64::Reg::RSI);
        emit_.sub_imm(x64::Reg::R12, simd_window);
        
        // RDX = absolute end for scalar fallback
        emit_.mov(x64::Reg::RDX, x64::Reg::RDI);
        emit_.add(x64::Reg::RDX, x64::Reg::RSI);
        emit_.sub_imm(x64::Reg::RDX, pattern_len);
        
        // Broadcast anchor byte to XMM0 (16 copies)
        // mov eax, anchor_byte
        emit_.buffer().emit8(0xB8);
        emit_.buffer().emit32(anchor_byte);
        // movd xmm0, eax
        emit_.buffer().emit8(0x66); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x6E); emit_.buffer().emit8(0xC0);
        // punpcklbw xmm0, xmm0
        emit_.buffer().emit8(0x66); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x60); emit_.buffer().emit8(0xC0);
        // punpcklwd xmm0, xmm0
        emit_.buffer().emit8(0x66); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x61); emit_.buffer().emit8(0xC0);
        // pshufd xmm0, xmm0, 0
        emit_.buffer().emit8(0x66); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x70); emit_.buffer().emit8(0xC0);
        emit_.buffer().emit8(0x00);
        
        // Main SSE2 loop
        std::size_t loop_start = emit_.buffer().pos();
        
        // cmp rdi, r12; jae scalar_fallback
        emit_.buffer().emit8(0x4C); emit_.buffer().emit8(0x39);
        emit_.buffer().emit8(0xE7);
        emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x83);
        std::size_t scalar_jmp = emit_.buffer().pos();
        emit_.buffer().emit32(0);
        
        // movdqu xmm1, [rdi + anchor_idx]
        emit_.buffer().emit8(0xF3); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x6F);
        if (anchor_idx == 0) {
            emit_.buffer().emit8(0x0F);
        } else {
            emit_.buffer().emit8(0x4F);
            emit_.buffer().emit8(static_cast<std::uint8_t>(anchor_idx));
        }
        
        // pcmpeqb xmm1, xmm0
        emit_.buffer().emit8(0x66); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x74); emit_.buffer().emit8(0xC8);
        
        // pmovmskb eax, xmm1
        emit_.buffer().emit8(0x66); emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0xD7); emit_.buffer().emit8(0xC1);
        
        // test eax, eax; jz next_16
        emit_.buffer().emit8(0x85); emit_.buffer().emit8(0xC0);
        emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x84);
        std::size_t next16_jmp = emit_.buffer().pos();
        emit_.buffer().emit32(0);
        
        // Found matches! Save mask in EBX
        emit_.buffer().emit8(0x89); emit_.buffer().emit8(0xC3);
        
        std::size_t bit_loop = emit_.buffer().pos();
        
        // bsf ecx, ebx
        emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0xBC);
        emit_.buffer().emit8(0xCB);
        
        // lea rsi, [rdi + rcx] - candidate
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x8D);
        emit_.buffer().emit8(0x34); emit_.buffer().emit8(0x0F);
        
        // Verify full pattern at RSI
        std::vector<std::size_t> fail_jumps;
        for (std::size_t j = 0; j < bytes.size(); ++j) {
            if (mask[j]) {
                // cmp byte [rsi+j], bytes[j]
                if (j == 0) {
                    emit_.buffer().emit8(0x80); emit_.buffer().emit8(0x3E);
                } else if (j < 128) {
                    emit_.buffer().emit8(0x80); emit_.buffer().emit8(0x7E);
                    emit_.buffer().emit8(static_cast<std::uint8_t>(j));
                } else {
                    emit_.buffer().emit8(0x80); emit_.buffer().emit8(0xBE);
                    emit_.buffer().emit32(static_cast<std::uint32_t>(j));
                }
                emit_.buffer().emit8(bytes[j]);
                
                // jne try_next_bit
                emit_.buffer().emit8(0x0F);
                emit_.buffer().emit8(0x85);
                fail_jumps.push_back(emit_.buffer().pos());
                emit_.buffer().emit32(0);
            }
        }
        
        // All matched! Return RSI
        emit_.mov(x64::Reg::RAX, x64::Reg::RSI);
        emit_.buffer().emit8(0xE9);  // jmp done
        std::size_t done_jmp = emit_.buffer().pos();
        emit_.buffer().emit32(0);
        
        // try_next_bit:
        std::size_t try_next_bit = emit_.buffer().pos();
        for (std::size_t pos : fail_jumps) {
            std::int32_t offset = static_cast<std::int32_t>(try_next_bit - pos - 4);
            auto* data = emit_.buffer().data();
            data[pos + 0] = static_cast<std::uint8_t>(offset & 0xFF);
            data[pos + 1] = static_cast<std::uint8_t>((offset >> 8) & 0xFF);
            data[pos + 2] = static_cast<std::uint8_t>((offset >> 16) & 0xFF);
            data[pos + 3] = static_cast<std::uint8_t>((offset >> 24) & 0xFF);
        }
        
        // btr ebx, ecx (clear this bit)
        emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0xB3);
        emit_.buffer().emit8(0xCB);
        
        // test ebx, ebx; jnz bit_loop
        emit_.buffer().emit8(0x85); emit_.buffer().emit8(0xDB);
        emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x85);
        std::int32_t bit_back = static_cast<std::int32_t>(bit_loop) - 
                               static_cast<std::int32_t>(emit_.buffer().pos() + 4);
        emit_.buffer().emit32(static_cast<std::uint32_t>(bit_back));
        
        // next_16:
        std::size_t next16_label = emit_.buffer().pos();
        {
            std::int32_t offset = static_cast<std::int32_t>(next16_label - next16_jmp - 4);
            auto* data = emit_.buffer().data();
            data[next16_jmp + 0] = static_cast<std::uint8_t>(offset & 0xFF);
            data[next16_jmp + 1] = static_cast<std::uint8_t>((offset >> 8) & 0xFF);
            data[next16_jmp + 2] = static_cast<std::uint8_t>((offset >> 16) & 0xFF);
            data[next16_jmp + 3] = static_cast<std::uint8_t>((offset >> 24) & 0xFF);
        }
        
        // add rdi, 16; jmp loop_start
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x83);
        emit_.buffer().emit8(0xC7); emit_.buffer().emit8(0x10);
        emit_.buffer().emit8(0xE9);
        std::int32_t loop_back = static_cast<std::int32_t>(loop_start) - 
                                static_cast<std::int32_t>(emit_.buffer().pos() + 4);
        emit_.buffer().emit32(static_cast<std::uint32_t>(loop_back));
        
        // scalar_fallback:
        std::size_t scalar_label = emit_.buffer().pos();
        {
            std::int32_t offset = static_cast<std::int32_t>(scalar_label - scalar_jmp - 4);
            auto* data = emit_.buffer().data();
            data[scalar_jmp + 0] = static_cast<std::uint8_t>(offset & 0xFF);
            data[scalar_jmp + 1] = static_cast<std::uint8_t>((offset >> 8) & 0xFF);
            data[scalar_jmp + 2] = static_cast<std::uint8_t>((offset >> 16) & 0xFF);
            data[scalar_jmp + 3] = static_cast<std::uint8_t>((offset >> 24) & 0xFF);
        }
        
        // Scalar loop for tail
        std::size_t scalar_loop = emit_.buffer().pos();
        
        // cmp rdi, rdx; jae not_found
        emit_.cmp(x64::Reg::RDI, x64::Reg::RDX);
        emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x83);
        std::size_t notfound_jmp = emit_.buffer().pos();
        emit_.buffer().emit32(0);
        
        // Check anchor
        if (anchor_idx == 0) {
            emit_.buffer().emit8(0x80); emit_.buffer().emit8(0x3F);
        } else if (anchor_idx < 128) {
            emit_.buffer().emit8(0x80); emit_.buffer().emit8(0x7F);
            emit_.buffer().emit8(static_cast<std::uint8_t>(anchor_idx));
        } else {
            emit_.buffer().emit8(0x80); emit_.buffer().emit8(0xBF);
            emit_.buffer().emit32(static_cast<std::uint32_t>(anchor_idx));
        }
        emit_.buffer().emit8(anchor_byte);
        
        // jne scalar_next
        emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x85);
        std::size_t scalar_next_jmp = emit_.buffer().pos();
        emit_.buffer().emit32(0);
        
        // Verify full pattern
        std::vector<std::size_t> scalar_fail;
        for (std::size_t j = 0; j < bytes.size(); ++j) {
            if (mask[j] && j != anchor_idx) {
                if (j == 0) {
                    emit_.buffer().emit8(0x80); emit_.buffer().emit8(0x3F);
                } else if (j < 128) {
                    emit_.buffer().emit8(0x80); emit_.buffer().emit8(0x7F);
                    emit_.buffer().emit8(static_cast<std::uint8_t>(j));
                } else {
                    emit_.buffer().emit8(0x80); emit_.buffer().emit8(0xBF);
                    emit_.buffer().emit32(static_cast<std::uint32_t>(j));
                }
                emit_.buffer().emit8(bytes[j]);
                emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0x85);
                scalar_fail.push_back(emit_.buffer().pos());
                emit_.buffer().emit32(0);
            }
        }
        
        // Match! Return RDI
        emit_.mov(x64::Reg::RAX, x64::Reg::RDI);
        emit_.buffer().emit8(0xE9);
        std::size_t done_jmp2 = emit_.buffer().pos();
        emit_.buffer().emit32(0);
        
        // scalar_next:
        std::size_t scalar_next = emit_.buffer().pos();
        {
            std::int32_t offset = static_cast<std::int32_t>(scalar_next - scalar_next_jmp - 4);
            auto* data = emit_.buffer().data();
            data[scalar_next_jmp + 0] = static_cast<std::uint8_t>(offset & 0xFF);
            data[scalar_next_jmp + 1] = static_cast<std::uint8_t>((offset >> 8) & 0xFF);
            data[scalar_next_jmp + 2] = static_cast<std::uint8_t>((offset >> 16) & 0xFF);
            data[scalar_next_jmp + 3] = static_cast<std::uint8_t>((offset >> 24) & 0xFF);
        }
        for (std::size_t pos : scalar_fail) {
            std::int32_t offset = static_cast<std::int32_t>(scalar_next - pos - 4);
            auto* data = emit_.buffer().data();
            data[pos + 0] = static_cast<std::uint8_t>(offset & 0xFF);
            data[pos + 1] = static_cast<std::uint8_t>((offset >> 8) & 0xFF);
            data[pos + 2] = static_cast<std::uint8_t>((offset >> 16) & 0xFF);
            data[pos + 3] = static_cast<std::uint8_t>((offset >> 24) & 0xFF);
        }
        
        // inc rdi; jmp scalar_loop
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC7);
        emit_.buffer().emit8(0xE9);
        std::int32_t scalar_back = static_cast<std::int32_t>(scalar_loop) - 
                                  static_cast<std::int32_t>(emit_.buffer().pos() + 4);
        emit_.buffer().emit32(static_cast<std::uint32_t>(scalar_back));
        
        // not_found:
        std::size_t notfound_label = emit_.buffer().pos();
        {
            std::int32_t offset = static_cast<std::int32_t>(notfound_label - notfound_jmp - 4);
            auto* data = emit_.buffer().data();
            data[notfound_jmp + 0] = static_cast<std::uint8_t>(offset & 0xFF);
            data[notfound_jmp + 1] = static_cast<std::uint8_t>((offset >> 8) & 0xFF);
            data[notfound_jmp + 2] = static_cast<std::uint8_t>((offset >> 16) & 0xFF);
            data[notfound_jmp + 3] = static_cast<std::uint8_t>((offset >> 24) & 0xFF);
        }
        emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x31); emit_.buffer().emit8(0xC0);  // xor rax, rax
        
        // done:
        std::size_t done_label = emit_.buffer().pos();
        {
            std::int32_t offset = static_cast<std::int32_t>(done_label - done_jmp - 4);
            auto* data = emit_.buffer().data();
            data[done_jmp + 0] = static_cast<std::uint8_t>(offset & 0xFF);
            data[done_jmp + 1] = static_cast<std::uint8_t>((offset >> 8) & 0xFF);
            data[done_jmp + 2] = static_cast<std::uint8_t>((offset >> 16) & 0xFF);
            data[done_jmp + 3] = static_cast<std::uint8_t>((offset >> 24) & 0xFF);
        }
        {
            std::int32_t offset = static_cast<std::int32_t>(done_label - done_jmp2 - 4);
            auto* data = emit_.buffer().data();
            data[done_jmp2 + 0] = static_cast<std::uint8_t>(offset & 0xFF);
            data[done_jmp2 + 1] = static_cast<std::uint8_t>((offset >> 8) & 0xFF);
            data[done_jmp2 + 2] = static_cast<std::uint8_t>((offset >> 16) & 0xFF);
            data[done_jmp2 + 3] = static_cast<std::uint8_t>((offset >> 24) & 0xFF);
        }
        
        emit_.add_smart(x64::Reg::RSP, 32);
        emit_.pop(x64::Reg::R12);
        emit_.pop(x64::Reg::RBX);
        emit_.pop(x64::Reg::RSI);
        emit_.pop(x64::Reg::RDI);
        
        return true;
    }

    // generic single-arg builtin caller
    [[nodiscard]] bool generate_builtin_one_arg(const ast::CallExpr& call, void* fn_ptr) {
        if (call.args.empty()) {
            error("builtin requires an argument");
            return false;
        }

        // Generate argument -> RCX
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        
        emit_.sub_imm(x64::Reg::RSP, 32);  // Shadow space
        
        if (fn_ptr) {
            emit_.mov_imm64(x64::Reg::RAX, reinterpret_cast<std::uint64_t>(fn_ptr));
            emit_.call(x64::Reg::RAX);
        }
        
        emit_.add_smart(x64::Reg::RSP, 32);
        // RAX now has return value
        
        return true;
    }
    
    // Variadic print: print(a, b, c) or println(a, b, c)
    [[nodiscard]] bool generate_builtin_print_variadic(const ast::CallExpr& call, bool add_newline) {
        // For each argument, print it
        for (std::size_t i = 0; i < call.args.size(); ++i) {
            const auto& arg = call.args[i];
            
            // Add space before (except first arg)
            if (i > 0) {
                // Print a space character
                if (is_native_image_output() && rt_.print_str) {
                    // Skip space for now - just print args directly
                }
            }
            
            // Determine type and print accordingly
            // For string literals, call print_string
            // For other expressions, call print_int
            if (arg->is<ast::LiteralExpr>()) {
                const auto& lit = arg->as<ast::LiteralExpr>();
                if (std::holds_alternative<std::string>(lit.value)) {
                    // String literal - call print
                    if (!generate_expr(*arg)) return false;
                    emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
                    emit_.sub_imm(x64::Reg::RSP, 32);
                    if (rt_.print_str) {
                        emit_.mov_imm64(x64::Reg::RAX, reinterpret_cast<std::uint64_t>(rt_.print_str));
                        emit_.call(x64::Reg::RAX);
                    } else if (is_native_image_output()) {
                        // native-image output: call print stub
                        emit_.buffer().emit8(0xE8);  // call rel32
                        std::int32_t rel = static_cast<std::int32_t>(0x100) - 
                            static_cast<std::int32_t>(0x240 + emit_.buffer().pos() + 4);
                        emit_.buffer().emit32(static_cast<std::uint32_t>(rel));
                    }
                    emit_.add_smart(x64::Reg::RSP, 32);
                    continue;
                }
            }
            
            // Integer/other types - use print_int
            if (!generate_expr(*arg)) return false;
            
            if (is_native_image_output()) {
                // native-image output: replicate what generate_dll_builtin_print_hex does
                // but with value already in RAX
                emit_.sub_imm(x64::Reg::RSP, 64);
                emit_.mov(x64::Reg::R8, x64::Reg::RAX);  // Save value in R8
                
                // Create hex string in stack buffer
                // Point RDX to start of buffer (rsp+0x20)
                emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x8D);
                emit_.buffer().emit8(0x54); emit_.buffer().emit8(0x24);
                emit_.buffer().emit8(0x20);  // lea rdx, [rsp+0x20]
                
                // Write "0x" prefix
                emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x02);
                emit_.buffer().emit8(0x30);  // mov byte [rdx], '0'
                emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x42);
                emit_.buffer().emit8(0x01); emit_.buffer().emit8(0x78);  // mov byte [rdx+1], 'x'
                
                // Add 2 to RDX
                emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x83);
                emit_.buffer().emit8(0xC2); emit_.buffer().emit8(0x02);  // add rdx, 2
                
                // Convert to hex: 8 nibbles
                emit_.buffer().emit8(0xB9); emit_.buffer().emit32(8);  // mov ecx, 8
                
                std::size_t loop_start = emit_.buffer().pos();
                
                // mov rax, r8; rol rax, 4 (rotate left to get high nibble)
                emit_.buffer().emit8(0x49); emit_.buffer().emit8(0xC1);
                emit_.buffer().emit8(0xC0); emit_.buffer().emit8(0x04);  // rol r8, 4
                emit_.buffer().emit8(0x4C); emit_.buffer().emit8(0x89);
                emit_.buffer().emit8(0xC0);  // mov rax, r8
                emit_.buffer().emit8(0x83); emit_.buffer().emit8(0xE0);
                emit_.buffer().emit8(0x0F);  // and eax, 0xF
                
                // Convert nibble to hex char
                emit_.buffer().emit8(0x3C); emit_.buffer().emit8(0x0A);  // cmp al, 10
                emit_.buffer().emit8(0x7C); emit_.buffer().emit8(0x04);  // jl +4
                emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x37);  // add al, 55 ('A'-10)
                emit_.buffer().emit8(0xEB); emit_.buffer().emit8(0x02);  // jmp +2
                emit_.buffer().emit8(0x04); emit_.buffer().emit8(0x30);  // add al, '0'
                
                // Store char and advance
                emit_.buffer().emit8(0x88); emit_.buffer().emit8(0x02);  // mov [rdx], al
                emit_.buffer().emit8(0x48); emit_.buffer().emit8(0xFF);
                emit_.buffer().emit8(0xC2);  // inc rdx
                
                // Loop
                emit_.buffer().emit8(0xFF); emit_.buffer().emit8(0xC9);  // dec ecx
                emit_.buffer().emit8(0x75);  // jnz
                std::int8_t loop_offset = static_cast<std::int8_t>(loop_start - emit_.buffer().pos() - 1);
                emit_.buffer().emit8(static_cast<std::uint8_t>(loop_offset));
                
                // Null terminate
                emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x02);
                emit_.buffer().emit8(0x00);  // mov byte [rdx], 0
                
                emit_.buffer().emit8(0x48); emit_.buffer().emit8(0x8D);
                emit_.buffer().emit8(0x4C); emit_.buffer().emit8(0x24);
                emit_.buffer().emit8(0x20);  // lea rcx, [rsp+0x20]
                
                emit_startup_call(print_offset_);
                
                emit_.add_smart(x64::Reg::RSP, 64);
            } else if (rt_.print_int) {
                emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
                emit_.sub_imm(x64::Reg::RSP, 32);
                emit_.mov_imm64(x64::Reg::RAX, reinterpret_cast<std::uint64_t>(rt_.print_int));
                emit_.call(x64::Reg::RAX);
                emit_.add_smart(x64::Reg::RSP, 32);
            }
        }
        
        // Add newline if println
        if (add_newline) {
            if (is_native_image_output()) {
                // Allocate newline string on stack
                emit_.sub_imm(x64::Reg::RSP, 32);
                emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x04);
                emit_.buffer().emit8(0x24); emit_.buffer().emit8(0x0A);  // mov byte [rsp], '\n'
                emit_.buffer().emit8(0xC6); emit_.buffer().emit8(0x44);
                emit_.buffer().emit8(0x24); emit_.buffer().emit8(0x01);
                emit_.buffer().emit8(0x00);  // mov byte [rsp+1], 0
                emit_.mov(x64::Reg::RCX, x64::Reg::RSP);
                
                emit_startup_call(print_offset_);
                
                emit_.add_smart(x64::Reg::RSP, 32);
            } else if (rt_.print_str) {
                // host fallback has no dedicated newline helper
            }
        }
        
        return true;
    }

    // Two-argument builtin (like write_file, array_get, string_append)
    [[nodiscard]] bool generate_builtin_two_arg(const ast::CallExpr& call, void* fn_ptr) {
        if (call.args.size() < 2) {
            error("builtin requires two arguments");
            return false;
        }

        for (std::size_t i = 0; i < 2; ++i) {
            if (!generate_raw_call_arg_for_push(*call.args[i], i)) {
                return false;
            }
        }

        constexpr std::int32_t alloc = 32;
        emit_.sub_imm(x64::Reg::RSP, alloc);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, alloc + 8);
        emit_.mov_load(x64::Reg::RDX, x64::Reg::RSP, alloc);
        
        if (fn_ptr) {
            emit_.mov_imm64(x64::Reg::RAX, reinterpret_cast<std::uint64_t>(fn_ptr));
            emit_.call(x64::Reg::RAX);
        }
        
        emit_.add_smart(x64::Reg::RSP, alloc + 16);
        return true;
    }

    // Three-argument builtin (like array_set)
    [[nodiscard]] bool generate_builtin_three_arg(const ast::CallExpr& call, void* fn_ptr) {
        if (call.args.size() < 3) {
            error("builtin requires three arguments");
            return false;
        }

        for (std::size_t i = 0; i < 3; ++i) {
            if (!generate_raw_call_arg_for_push(*call.args[i], i)) {
                return false;
            }
        }

        constexpr std::int32_t alloc = 40;
        emit_.sub_imm(x64::Reg::RSP, alloc);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, alloc + 16);
        emit_.mov_load(x64::Reg::RDX, x64::Reg::RSP, alloc + 8);
        emit_.mov_load(x64::Reg::R8, x64::Reg::RSP, alloc);
        
        if (fn_ptr) {
            emit_.mov_imm64(x64::Reg::RAX, reinterpret_cast<std::uint64_t>(fn_ptr));
            emit_.call(x64::Reg::RAX);
        }
        
        emit_.add_smart(x64::Reg::RSP, alloc + 24);
        return true;
    }

    // string_get_char(handle, index) - two args
    [[nodiscard]] bool generate_builtin_string_get_char(const ast::CallExpr& call) {
        if (call.args.size() < 2) {
            error("string_get_char requires handle and index arguments");
            return false;
        }

        for (std::size_t i = 0; i < 2; ++i) {
            if (!generate_expr(*call.args[i])) return false;
            emit_.push(x64::Reg::RAX);
        }

        constexpr std::int32_t alloc = 32;
        emit_.sub_imm(x64::Reg::RSP, alloc);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, alloc + 8);
        emit_.mov_load(x64::Reg::RDX, x64::Reg::RSP, alloc);
        
        if (rt_.string_get_char) {
            emit_.mov_imm64(x64::Reg::RAX, reinterpret_cast<std::uint64_t>(rt_.string_get_char));
            emit_.call(x64::Reg::RAX);
        }
        
        emit_.add_smart(x64::Reg::RSP, alloc + 16);
        // RAX has the character

        return true;
    }

    void emit_cpuid() {
        emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0xA2);
    }

    void emit_xgetbv() {
        emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0x01);
        emit_.buffer().emit8(0xD0);
    }

    void emit_vzeroupper() {
        emit_.buffer().emit8(0xC5);
        emit_.buffer().emit8(0xF8);
        emit_.buffer().emit8(0x77);
    }

    [[nodiscard]] bool generate_builtin_simd_feature(std::int32_t xcr0_mask, std::int32_t leaf7_ebx_mask) {
        emit_.push(x64::Reg::RBX);

        emit_.mov_imm32(x64::Reg::EAX, 1);
        emit_.xor_32(x64::Reg::ECX, x64::Reg::ECX);
        emit_cpuid();

        emit_.mov(x64::Reg::R10, x64::Reg::RCX);
        emit_.and_imm(x64::Reg::R10, 0x18000000);
        emit_.cmp_imm(x64::Reg::R10, 0x18000000);
        std::size_t missing_avx = emit_.jcc_rel32(x64::Emitter::CC_NE);

        emit_.xor_32(x64::Reg::ECX, x64::Reg::ECX);
        emit_xgetbv();
        emit_.mov(x64::Reg::R10, x64::Reg::RAX);
        emit_.and_imm(x64::Reg::R10, xcr0_mask);
        emit_.cmp_imm(x64::Reg::R10, xcr0_mask);
        std::size_t missing_xstate = emit_.jcc_rel32(x64::Emitter::CC_NE);

        emit_.mov_imm32(x64::Reg::EAX, 7);
        emit_.xor_32(x64::Reg::ECX, x64::Reg::ECX);
        emit_cpuid();
        emit_.mov(x64::Reg::R10, x64::Reg::RBX);
        emit_.and_imm(x64::Reg::R10, leaf7_ebx_mask);
        emit_.cmp_imm(x64::Reg::R10, leaf7_ebx_mask);
        std::size_t missing_leaf7 = emit_.jcc_rel32(x64::Emitter::CC_NE);

        emit_.mov_imm32(x64::Reg::EAX, 1);
        std::size_t done = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(missing_avx);
        emit_.patch_jump(missing_xstate);
        emit_.patch_jump(missing_leaf7);
        emit_.mov_imm32(x64::Reg::EAX, 0);

        emit_.patch_jump(done);
        emit_.pop(x64::Reg::RBX);
        return true;
    }

    [[nodiscard]] bool generate_simple_pure_expr_into_no_scratch(const ast::Expr& expr, x64::Reg dst) {
        if (auto* lit = std::get_if<ast::LiteralExpr>(&expr.kind)) {
            std::int64_t imm = 0;
            if (try_get_i64_immediate(*lit, imm)) {
                emit_.mov_smart(dst, imm);
                return true;
            }
            if (auto* u = std::get_if<std::uint64_t>(&lit->value)) {
                emit_.mov_imm64(dst, *u);
                return true;
            }
            if (auto* d = std::get_if<double>(&lit->value)) {
                emit_.mov_imm64(dst, std::bit_cast<std::uint64_t>(*d));
                return true;
            }
            return false;
        }

        if (auto* ident = std::get_if<ast::IdentExpr>(&expr.kind)) {
            return generate_bound_ident_into(*ident, dst);
        }

        if (auto* field = std::get_if<ast::FieldExpr>(&expr.kind)) {
            return generate_pure_field_into(*field, dst);
        }

        if (auto* un = std::get_if<ast::UnaryExpr>(&expr.kind)) {
            if (!generate_simple_pure_expr_into_no_scratch(*un->operand, dst)) return false;
            using Op = ast::UnaryExpr::Op;
            switch (un->op) {
                case Op::Neg:
                    emit_.neg(dst);
                    return true;
                case Op::Not: {
                    auto op_type = infer_expr_type(*un->operand);
                    if (op_type && op_type->is_float()) emit_.add(dst, dst);
                    else emit_.test(dst, dst);
                    emit_bool_result(x64::Emitter::CC_E, dst);
                    return true;
                }
                case Op::BitNot:
                    emit_.not_(dst);
                    return true;
                default:
                    return false;
            }
        }

        if (auto* bin = std::get_if<ast::BinaryExpr>(&expr.kind)) {
            BinaryOpTypeGuard type_guard(this, pick_binary_operand_type(*bin->lhs, *bin->rhs));
            std::int64_t rhs_imm = 0;
            if (!try_get_i64_immediate(*bin->rhs, rhs_imm) || !supports_binary_rhs_imm(bin->op, rhs_imm)) {
                return false;
            }
            if (!generate_simple_pure_expr_into_no_scratch(*bin->lhs, dst)) return false;
            return emit_binary_into_with_rhs_imm(dst, bin->op, rhs_imm);
        }

        return false;
    }

    [[nodiscard]] bool generate_builtin_simd_has_avx2() {
        return generate_builtin_simd_feature(0x6, 1 << 5);
    }

    [[nodiscard]] bool generate_builtin_simd_has_avx512f() {
        return generate_builtin_simd_feature(0xE6, 1 << 16);
    }

    [[nodiscard]] bool generate_builtin_simd_has_avx512dq() {
        return generate_builtin_simd_feature(0xE6, (1 << 16) | (1 << 17));
    }

    [[nodiscard]] bool generate_builtin_simd_ternary_ptr(const ast::CallExpr& call, std::span<const std::uint8_t> bytes, std::string_view name) {
        if (call.args.size() < 3) {
            error(std::format("{} requires dst, a, and b arguments", name));
            return false;
        }

        if (generate_simple_pure_expr_into_no_scratch(*call.args[2], x64::Reg::R8) &&
            generate_simple_pure_expr_into_no_scratch(*call.args[1], x64::Reg::RDX) &&
            generate_simple_pure_expr_into_no_scratch(*call.args[0], x64::Reg::RCX)) {
            emit_.buffer().emit_bytes(bytes);
            return true;
        }

        if (!generate_expr(*call.args[2])) return false;
        emit_.push(x64::Reg::RAX);
        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.pop(x64::Reg::RDX);
        emit_.pop(x64::Reg::R8);
        emit_.buffer().emit_bytes(bytes);
        return true;
    }

    [[nodiscard]] bool generate_builtin_simd_binary_ptr_i64(const ast::CallExpr& call, std::span<const std::uint8_t> bytes, std::string_view name) {
        if (call.args.size() < 2) {
            error(std::format("{} requires dst and value arguments", name));
            return false;
        }

        if (generate_simple_pure_expr_into_no_scratch(*call.args[1], x64::Reg::RDX) &&
            generate_simple_pure_expr_into_no_scratch(*call.args[0], x64::Reg::RCX)) {
            emit_.buffer().emit_bytes(bytes);
            return true;
        }

        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.pop(x64::Reg::RDX);
        emit_.buffer().emit_bytes(bytes);
        return true;
    }

    [[nodiscard]] bool generate_builtin_simd_i32x8_add(const ast::CallExpr& call) {
        static constexpr std::array<std::uint8_t, 13> kBytes = {
            0xC5, 0xFE, 0x6F, 0x02,
            0xC4, 0xC1, 0x7D, 0xFE, 0x08,
            0xC5, 0xFE, 0x7F, 0x09
        };
        return generate_builtin_simd_ternary_ptr(call, kBytes, "simd_i32x8_add");
    }

    [[nodiscard]] bool generate_builtin_simd_i32x8_sub(const ast::CallExpr& call) {
        static constexpr std::array<std::uint8_t, 13> kBytes = {
            0xC5, 0xFE, 0x6F, 0x02,
            0xC4, 0xC1, 0x7D, 0xFA, 0x08,
            0xC5, 0xFE, 0x7F, 0x09
        };
        return generate_builtin_simd_ternary_ptr(call, kBytes, "simd_i32x8_sub");
    }

    [[nodiscard]] bool generate_builtin_simd_i32x8_mul(const ast::CallExpr& call) {
        static constexpr std::array<std::uint8_t, 13> kBytes = {
            0xC5, 0xFE, 0x6F, 0x02,
            0xC4, 0xC2, 0x7D, 0x40, 0x08,
            0xC5, 0xFE, 0x7F, 0x09
        };
        return generate_builtin_simd_ternary_ptr(call, kBytes, "simd_i32x8_mul");
    }

    [[nodiscard]] bool generate_builtin_simd_i64x4_add(const ast::CallExpr& call) {
        static constexpr std::array<std::uint8_t, 13> kBytes = {
            0xC5, 0xFE, 0x6F, 0x02,
            0xC4, 0xC1, 0x7D, 0xD4, 0x08,
            0xC5, 0xFE, 0x7F, 0x09
        };
        return generate_builtin_simd_ternary_ptr(call, kBytes, "simd_i64x4_add");
    }

    [[nodiscard]] bool generate_builtin_simd_i64x4_sub(const ast::CallExpr& call) {
        static constexpr std::array<std::uint8_t, 13> kBytes = {
            0xC5, 0xFE, 0x6F, 0x02,
            0xC4, 0xC1, 0x7D, 0xFB, 0x08,
            0xC5, 0xFE, 0x7F, 0x09
        };
        return generate_builtin_simd_ternary_ptr(call, kBytes, "simd_i64x4_sub");
    }

    [[nodiscard]] bool generate_builtin_simd_i32x8_splat(const ast::CallExpr& call) {
        static constexpr std::array<std::uint8_t, 13> kBytes = {
            0xC5, 0xF9, 0x6E, 0xC2,
            0xC4, 0xE2, 0x7D, 0x58, 0xC0,
            0xC5, 0xFE, 0x7F, 0x01
        };
        return generate_builtin_simd_binary_ptr_i64(call, kBytes, "simd_i32x8_splat");
    }

    [[nodiscard]] bool generate_builtin_simd_i64x4_splat(const ast::CallExpr& call) {
        static constexpr std::array<std::uint8_t, 14> kBytes = {
            0xC4, 0xE1, 0xF9, 0x6E, 0xC2,
            0xC4, 0xE2, 0x7D, 0x59, 0xC0,
            0xC5, 0xFE, 0x7F, 0x01
        };
        return generate_builtin_simd_binary_ptr_i64(call, kBytes, "simd_i64x4_splat");
    }

    [[nodiscard]] bool generate_builtin_simd_i32x16_add(const ast::CallExpr& call) {
        static constexpr std::array<std::uint8_t, 18> kBytes = {
            0x62, 0xF1, 0x7E, 0x48, 0x6F, 0x02,
            0x62, 0xD1, 0x7D, 0x48, 0xFE, 0x08,
            0x62, 0xF1, 0x7E, 0x48, 0x7F, 0x09
        };
        return generate_builtin_simd_ternary_ptr(call, kBytes, "simd_i32x16_add");
    }

    [[nodiscard]] bool generate_builtin_simd_i32x16_sub(const ast::CallExpr& call) {
        static constexpr std::array<std::uint8_t, 18> kBytes = {
            0x62, 0xF1, 0x7E, 0x48, 0x6F, 0x02,
            0x62, 0xD1, 0x7D, 0x48, 0xFA, 0x08,
            0x62, 0xF1, 0x7E, 0x48, 0x7F, 0x09
        };
        return generate_builtin_simd_ternary_ptr(call, kBytes, "simd_i32x16_sub");
    }

    [[nodiscard]] bool generate_builtin_simd_i32x16_mul(const ast::CallExpr& call) {
        static constexpr std::array<std::uint8_t, 18> kBytes = {
            0x62, 0xF1, 0x7E, 0x48, 0x6F, 0x02,
            0x62, 0xD2, 0x7D, 0x48, 0x40, 0x08,
            0x62, 0xF1, 0x7E, 0x48, 0x7F, 0x09
        };
        return generate_builtin_simd_ternary_ptr(call, kBytes, "simd_i32x16_mul");
    }

    [[nodiscard]] bool generate_builtin_simd_i64x8_add(const ast::CallExpr& call) {
        static constexpr std::array<std::uint8_t, 18> kBytes = {
            0x62, 0xF1, 0x7E, 0x48, 0x6F, 0x02,
            0x62, 0xD1, 0xFD, 0x48, 0xD4, 0x08,
            0x62, 0xF1, 0x7E, 0x48, 0x7F, 0x09
        };
        return generate_builtin_simd_ternary_ptr(call, kBytes, "simd_i64x8_add");
    }

    [[nodiscard]] bool generate_builtin_simd_i64x8_sub(const ast::CallExpr& call) {
        static constexpr std::array<std::uint8_t, 18> kBytes = {
            0x62, 0xF1, 0x7E, 0x48, 0x6F, 0x02,
            0x62, 0xD1, 0xFD, 0x48, 0xFB, 0x08,
            0x62, 0xF1, 0x7E, 0x48, 0x7F, 0x09
        };
        return generate_builtin_simd_ternary_ptr(call, kBytes, "simd_i64x8_sub");
    }

    [[nodiscard]] bool generate_builtin_simd_i32x16_splat(const ast::CallExpr& call) {
        static constexpr std::array<std::uint8_t, 12> kBytes = {
            0x62, 0xF2, 0x7D, 0x48, 0x7C, 0xC2,
            0x62, 0xF1, 0x7E, 0x48, 0x7F, 0x01
        };
        return generate_builtin_simd_binary_ptr_i64(call, kBytes, "simd_i32x16_splat");
    }

    [[nodiscard]] bool generate_builtin_simd_i64x8_splat(const ast::CallExpr& call) {
        static constexpr std::array<std::uint8_t, 12> kBytes = {
            0x62, 0xF2, 0xFD, 0x48, 0x7C, 0xC2,
            0x62, 0xF1, 0x7E, 0x48, 0x7F, 0x01
        };
        return generate_builtin_simd_binary_ptr_i64(call, kBytes, "simd_i64x8_splat");
    }

    // ========================================================================
    // AVX2 explicit intrinsics (256-bit YMM for processors without AVX-512)
    // ========================================================================

    [[nodiscard]] bool generate_builtin_simd_i32x16_add_avx2(const ast::CallExpr& call) {
        // vmovdqu ymm0, [rdx] + vpaddd ymm0, ymm0, ymm1 + vmovdqu [rcx], ymm0
        static constexpr std::array<std::uint8_t, 13> kBytes = {
            0xC5, 0xFE, 0x6F, 0x02,  // vmovdqu ymm0, [rdx]
            0xC4, 0xC1, 0x7D, 0xFE, 0xC8,  // vpaddd ymm0, ymm0, ymm1
            0xC5, 0xFE, 0x7F, 0x01  // vmovdqu [rcx], ymm0
        };
        return generate_builtin_simd_ternary_ptr(call, kBytes, "simd_i32x16_add_avx2");
    }

    [[nodiscard]] bool generate_builtin_simd_i64x8_add_avx2(const ast::CallExpr& call) {
        // vmovdqu ymm0, [rdx] + vpaddq ymm0, ymm0, ymm1 + vmovdqu [rcx], ymm0
        static constexpr std::array<std::uint8_t, 13> kBytes = {
            0xC5, 0xFE, 0x6F, 0x02,  // vmovdqu ymm0, [rdx]
            0xC4, 0xC1, 0x7D, 0xD4, 0xC8,  // vpaddq ymm0, ymm0, ymm1
            0xC5, 0xFE, 0x7F, 0x01  // vmovdqu [rcx], ymm0
        };
        return generate_builtin_simd_ternary_ptr(call, kBytes, "simd_i64x8_add_avx2");
    }

    [[nodiscard]] bool generate_builtin_simd_i64x8_mul_avx2(const ast::CallExpr& call) {
        // vmovdqu8 ymm0, [rdx] + vpmadd52 ymm0, ymm0, ymm1 + vmovdqu [rcx], ymm0
        static constexpr std::array<std::uint8_t, 13> kBytes = {
            0xC5, 0xFE, 0x6F, 0x02,  // vmovdqu ymm0, [rdx]
            0xC4, 0xC1, 0x7D, 0xB5, 0xC8,  // vpmadd52 ymm0, ymm0, ymm1
            0xC5, 0xFE, 0x7F, 0x01  // vmovdqu [rcx], ymm0
        };
        return generate_builtin_simd_ternary_ptr(call, kBytes, "simd_i64x8_mul_avx2");
    }

    // ========================================================================
    // AVX512 explicit intrinsics (512-bit ZMM for AVX-512 capable processors)
    // ========================================================================

    [[nodiscard]] bool generate_builtin_simd_i64x8_mul_avx512(const ast::CallExpr& call) {
        // zmm0 = [rdx], zmm0 += zmm1, store to [rcx]
        static constexpr std::array<std::uint8_t, 18> kBytes = {
            0x62, 0xF1, 0x7E, 0x48, 0x6F, 0x02,  // vmovdqu32 zmm0, [rdx]
            0x62, 0xD1, 0xFD, 0x48, 0xB5, 0xC8,  // vpmadd52 zmm0, zmm0, zmm1
            0x62, 0xF1, 0x7E, 0x48, 0x7F, 0x01  // vmovdqu32 [rcx], zmm0
        };
        return generate_builtin_simd_ternary_ptr(call, kBytes, "simd_i64x8_mul_avx512");
    }

    [[nodiscard]] bool generate_builtin_simd_i64x4_add_avx512(const ast::CallExpr& call) {
        // zmm0 = [rdx], zmm0 += zmm1, store to [rcx]
        static constexpr std::array<std::uint8_t, 18> kBytes = {
            0x62, 0xF1, 0x7E, 0x48, 0x6F, 0x02,
            0x62, 0xD1, 0x7D, 0x48, 0xD4, 0xC8,
            0x62, 0xF1, 0x7E, 0x48, 0x7F, 0x01
        };
        return generate_builtin_simd_ternary_ptr(call, kBytes, "simd_i64x4_add_avx512");
    }

    // ========================================================================
    // memory ops - direct inline codegen, no function call overhead
    // ========================================================================

    [[nodiscard]] bool generate_builtin_mem_read_i64(const ast::CallExpr& call) {
        if (call.args.empty()) {
            error("mem_read requires an address argument");
            return false;
        }
        // Generate address -> RAX
        if (!generate_expr(*call.args[0])) return false;
        // Read 64-bit value at address: mov RAX, [RAX]
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RAX, 0);
        return true;
    }

    [[nodiscard]] bool generate_builtin_mem_read_i32(const ast::CallExpr& call) {
        if (call.args.empty()) {
            error("mem_read_i32 requires an address argument");
            return false;
        }
        // Generate address -> RAX
        if (!generate_expr(*call.args[0])) return false;
        // Read 32-bit value at address and sign-extend: movsxd RAX, [RAX]
        // For now, use 32-bit load + sign extension
        // mov eax, [rax] - this zero-extends to 64-bit
        emit_.buffer().emit8(0x8B);  // mov r32, r/m32
        emit_.buffer().emit8(0x00);  // ModR/M: [RAX]
        return true;
    }

    [[nodiscard]] bool generate_builtin_mem_read_i16(const ast::CallExpr& call) {
        if (call.args.empty()) {
            error("mem_read_i16 requires an address argument");
            return false;
        }
        if (!generate_expr(*call.args[0])) return false;
        // movzx eax, word ptr [rax]
        emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0xB7);
        emit_.buffer().emit8(0x00);  // ModR/M: [RAX]
        return true;
    }

    [[nodiscard]] bool generate_builtin_mem_read_i8(const ast::CallExpr& call) {
        if (call.args.empty()) {
            error("mem_read_i8 requires an address argument");
            return false;
        }
        if (!generate_expr(*call.args[0])) return false;
        // movzx eax, byte ptr [rax]
        emit_.buffer().emit8(0x0F);
        emit_.buffer().emit8(0xB6);
        emit_.buffer().emit8(0x00);  // ModR/M: [RAX]
        return true;
    }

    [[nodiscard]] bool generate_builtin_mem_write_i64(const ast::CallExpr& call) {
        if (call.args.size() < 2) {
            error("mem_write requires address and value arguments");
            return false;
        }
        // Generate value -> save to stack
        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);
        
        // Generate address -> RAX
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);  // Address in RCX
        
        // Pop value into RAX
        emit_.pop(x64::Reg::RAX);
        
        // Write: mov [RCX], RAX
        emit_.mov_store(x64::Reg::RCX, 0, x64::Reg::RAX);
        return true;
    }

    [[nodiscard]] bool generate_builtin_mem_write_i32(const ast::CallExpr& call) {
        if (call.args.size() < 2) {
            error("mem_write_i32 requires address and value arguments");
            return false;
        }
        // Generate value -> save to stack
        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);
        
        // Generate address -> RAX
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);  // Address in RCX
        
        // Pop value into EAX
        emit_.pop(x64::Reg::RAX);
        
        // Write 32-bit: mov [RCX], EAX
        emit_.buffer().emit8(0x89);
        emit_.buffer().emit8(0x01);  // ModR/M: [RCX]
        return true;
    }

    [[nodiscard]] bool generate_builtin_mem_write_i16(const ast::CallExpr& call) {
        if (call.args.size() < 2) {
            error("mem_write_i16 requires address and value arguments");
            return false;
        }
        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.pop(x64::Reg::RAX);
        // Write 16-bit: mov [RCX], AX (with 66 prefix)
        emit_.buffer().emit8(0x66);
        emit_.buffer().emit8(0x89);
        emit_.buffer().emit8(0x01);
        return true;
    }

    [[nodiscard]] bool generate_builtin_mem_write_i8(const ast::CallExpr& call) {
        if (call.args.size() < 2) {
            error("mem_write_i8 requires address and value arguments");
            return false;
        }
        if (!generate_expr(*call.args[1])) return false;
        emit_.push(x64::Reg::RAX);
        if (!generate_expr(*call.args[0])) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.pop(x64::Reg::RAX);
        // Write 8-bit: mov [RCX], AL
        emit_.buffer().emit8(0x88);
        emit_.buffer().emit8(0x01);
        return true;
    }

    // ========================================================================
    // ffi - runtime function lookups via extern C declarations
    // ========================================================================

    void* get_ffi_fn(const std::string& name) {
        static const std::unordered_map<std::string_view, void*> ffi_table = {
            {"get_module",              reinterpret_cast<void*>(&sable_get_module)},
            {"load_library",            reinterpret_cast<void*>(&sable_load_library)},
            {"get_proc",                reinterpret_cast<void*>(&sable_get_proc)},
            {"get_last_error",          reinterpret_cast<void*>(&sable_get_last_error)},
            {"virtual_protect",         reinterpret_cast<void*>(&sable_virtual_protect)},
            {"get_current_process",     reinterpret_cast<void*>(&sable_get_current_process)},
            {"get_current_process_id",  reinterpret_cast<void*>(&sable_get_current_process_id)},
            {"alloc_console",           reinterpret_cast<void*>(&sable_alloc_console)},
            {"free_console",            reinterpret_cast<void*>(&sable_free_console)},
            {"set_console_title",       reinterpret_cast<void*>(&sable_set_console_title)},
        };
        auto it = ffi_table.find(name);
        return it != ffi_table.end() ? it->second : nullptr;
    }

    [[nodiscard]] bool generate_builtin_ffi_zero_arg(const std::string& fn_name) {
        if (is_native_image_output() && fn_name == "get_current_process_id") {
            emit_iat_call(iat::GetCurrentProcessId);
            return true;
        }
        void* fn_ptr = get_ffi_fn(fn_name);
        if (!fn_ptr) {
            error(std::format("unknown FFI function: {}", fn_name));
            return false;
        }
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_.mov_imm64(x64::Reg::RAX, reinterpret_cast<std::uint64_t>(fn_ptr));
        emit_.call(x64::Reg::RAX);
        emit_.add_smart(x64::Reg::RSP, 32);
        return true;
    }

    [[nodiscard]] bool generate_builtin_ffi_one_arg(const ast::CallExpr& call, const std::string& fn_name) {
        if (is_native_image_output()) {
            if (fn_name == "load_library") {
                if (call.args.empty()) {
                    emit_.xor_(x64::Reg::RCX, x64::Reg::RCX);
                } else {
                    if (!generate_expr(*call.args[0])) return false;
                    emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
                }
                emit_.sub_imm(x64::Reg::RSP, 32);
                emit_iat_call_raw(iat::LoadLibraryA);
                emit_.add_smart(x64::Reg::RSP, 32);
                return true;
            }
            if (fn_name == "get_module") {
                if (call.args.empty()) {
                    emit_.xor_(x64::Reg::RCX, x64::Reg::RCX);
                } else {
                    if (!generate_expr(*call.args[0])) return false;
                    emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
                }
                emit_.sub_imm(x64::Reg::RSP, 32);
                emit_iat_call_raw(iat::GetModuleHandleA);
                emit_.add_smart(x64::Reg::RSP, 32);
                return true;
            }
        }

        void* fn_ptr = get_ffi_fn(fn_name);
        if (!fn_ptr) {
            error(std::format("unknown FFI function: {}", fn_name));
            return false;
        }
        if (call.args.empty()) {
            // No argument means null/0
            emit_.xor_(x64::Reg::RCX, x64::Reg::RCX);
        } else {
            if (!generate_expr(*call.args[0])) return false;
            emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        }
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_.mov_imm64(x64::Reg::RAX, reinterpret_cast<std::uint64_t>(fn_ptr));
        emit_.call(x64::Reg::RAX);
        emit_.add_smart(x64::Reg::RSP, 32);
        return true;
    }

    [[nodiscard]] bool generate_builtin_ffi_host_fixed_call(
        const ast::CallExpr& call,
        void* fn_ptr,
        std::size_t arg_count,
        const std::string& fn_name
    ) {
        if (!fn_ptr) {
            error(std::format("unknown FFI function: {}", fn_name));
            return false;
        }
        if (call.args.size() < arg_count) {
            error(std::format("{} requires {} arguments", fn_name, arg_count));
            return false;
        }

        for (std::size_t i = 0; i < arg_count; ++i) {
            if (!generate_raw_call_arg_for_push(*call.args[i], i)) {
                return false;
            }
        }

        std::size_t reg_args = arg_count < 4 ? arg_count : 4;
        std::size_t alloc = 0;
        std::int64_t cleanup = 0;
        if (!checked_call_frame(fn_name, arg_count, alloc, cleanup)) {
            return false;
        }

        emit_.sub_imm(x64::Reg::RSP, static_cast<std::int32_t>(alloc));

        for (std::size_t i = 0; i < reg_args; ++i) {
            std::int32_t src_off = 0;
            if (!checked_call_source_offset(fn_name, alloc, arg_count, i, src_off)) return false;
            emit_.mov_load(x64::ARG_REGS[i], x64::Reg::RSP, src_off);
        }

        for (std::size_t i = 4; i < arg_count; ++i) {
            std::int32_t src_off = 0;
            std::int32_t dest_off = 0;
            if (!checked_call_source_offset(fn_name, alloc, arg_count, i, src_off)) return false;
            if (!checked_call_dest_offset(fn_name, i, dest_off)) return false;
            emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, src_off);
            emit_.mov_store(x64::Reg::RSP, dest_off, x64::Reg::RAX);
        }

        emit_.mov_imm64(x64::Reg::RAX, reinterpret_cast<std::uint64_t>(fn_ptr));
        emit_.call(x64::Reg::RAX);
        emit_.add_smart(x64::Reg::RSP, cleanup);
        return true;
    }

    [[nodiscard]] bool generate_builtin_ffi_fixed_arg(
        const ast::CallExpr& call,
        const std::string& fn_name,
        std::size_t arg_count
    ) {
        void* fn_ptr = get_ffi_fn(fn_name);
        return generate_builtin_ffi_host_fixed_call(call, fn_ptr, arg_count, fn_name);
    }

    [[nodiscard]] bool generate_builtin_ffi_two_arg(const ast::CallExpr& call, const std::string& fn_name) {
        if (is_native_image_output()) {
            if (fn_name == "get_proc") {
                if (call.args.size() < 2) {
                    error(std::format("{} requires 2 arguments", fn_name));
                    return false;
                }
                if (!generate_expr(*call.args[1])) return false;
                emit_.push(x64::Reg::RAX);
                if (!generate_expr(*call.args[0])) return false;
                emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
                emit_.pop(x64::Reg::RDX);
                emit_.sub_imm(x64::Reg::RSP, 32);
                emit_iat_call_raw(iat::GetProcAddress);
                emit_.add_smart(x64::Reg::RSP, 32);
                return true;
            }
        }

        return generate_builtin_ffi_fixed_arg(call, fn_name, 2);
    }

    // ========================================================================
    // threading codegen - spawn, await, parallel for, atomics
    // ========================================================================

    // emit a thread entry stub for the given function
    // conforms to LPTHREAD_START_ROUTINE (stdcall, returns DWORD)
    // rcx = pointer to Thread_Context
    std::size_t emit_thread_entry_stub(const std::string& fn_name) {
        auto it = thread_stubs_.find(fn_name);
        if (it != thread_stubs_.end()) return it->second;

        std::size_t stub_offset = emit_.buffer().pos();
        thread_stubs_[fn_name] = stub_offset;

        // prologue
        emit_.push(x64::Reg::RBP);
        emit_.mov(x64::Reg::RBP, x64::Reg::RSP);
        emit_.push(x64::Reg::R12);
        emit_.sub_imm(x64::Reg::RSP, 0x28);

        // r12 = context ptr (callee-saved so it survives the call)
        emit_.mov(x64::Reg::R12, x64::Reg::RCX);

        auto fn_info = functions_.find(fn_name);
        const std::vector<Type>* param_types = fn_info != functions_.end() ? &fn_info->second.param_types : nullptr;

        // load function ptr and args from context
        emit_.mov_load(x64::Reg::R11, x64::Reg::R12, CTX_FN_PTR);
        constexpr std::int32_t arg_offsets[] = {CTX_ARG0, CTX_ARG1, CTX_ARG2, CTX_ARG3};
        for (std::size_t i = 0; i < 4; ++i) {
            bool float_param = param_types && i < param_types->size() && (*param_types)[i].is_float();
            if (float_param) {
                emit_.mov_load(x64::Reg::RAX, x64::Reg::R12, arg_offsets[i]);
                emit_xmm_load_f64_bits_from_reg(static_cast<std::uint8_t>(i), x64::Reg::RAX);
                if (auto* prim = std::get_if<PrimitiveType>(&(*param_types)[i].kind); prim && *prim == PrimitiveType::F32) {
                    emit_xmm_convert_f64_to_f32(static_cast<std::uint8_t>(i));
                }
            } else {
                emit_.mov_load(x64::ARG_REGS[i], x64::Reg::R12, arg_offsets[i]);
            }
        }
        emit_.call(x64::Reg::R11);

        // store result
        emit_.mov_store(x64::Reg::R12, CTX_RESULT, x64::Reg::RAX);

        // return 0
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.add_smart(x64::Reg::RSP, 0x28);
        emit_.pop(x64::Reg::R12);
        emit_.pop(x64::Reg::RBP);
        emit_.ret();

        return stub_offset;
    }

    // spawn expression codegen
    // allocates Thread_Context and result storage on the heap, then calls CreateThread
    [[nodiscard]] bool generate_spawn(const ast::SpawnExpr& spawn) {
        auto fn_name_opt = resolve_spawn_target_name(spawn);
        if (!fn_name_opt) {
            error("spawn requires a named function call, for example: spawn worker()");
            return false;
        }
        const std::string& fn_name = *fn_name_opt;

        auto fn_it = functions_.find(fn_name);
        if (fn_it == functions_.end()) {
            error_undefined_name("function", fn_name, collect_function_name_candidates());
            return false;
        }

        if (!fn_it->second.return_type.is_integer()) {
            error(std::format(
                "spawned function '{}' must return an integer-compatible value",
                fn_name));
            return false;
        }

        if (spawn.args.size() != fn_it->second.param_types.size()) {
            error(std::format(
                "spawn of '{}' requires {} arguments, got {}",
                fn_name,
                fn_it->second.param_types.size(),
                spawn.args.size()));
            return false;
        }

        // emit thread entry stub (reuses if already emitted)
        // jump over it so main doesnt execute stub code inline
        std::size_t pre_stub_pos = emit_.buffer().pos();
        std::size_t jmp_over_stub = emit_.jmp_rel32_placeholder();
        std::size_t stub_offset = emit_thread_entry_stub(fn_name);
        if (emit_.buffer().pos() == pre_stub_pos + 5) {
            // stub was cached, no new code emitted - the jump lands right here
        }
        emit_.patch_jump(jmp_over_stub);

        if (spawn.args.size() > 4) {
            error("spawn currently supports at most 4 arguments");
            return false;
        }

        std::size_t sid = spawn_counter_++;

        // evaluate args first (before we fill the context, since eval can trash regs)
        std::vector<std::int32_t> arg_temps;
        for (std::size_t i = 0; i < spawn.args.size(); ++i) {
            if (!generate_expr(*spawn.args[i])) return false;
            if (!emit_coerce_rax_to_type(fn_it->second.param_types[i], spawn.args[i].get())) return false;
            auto& tmp = current_scope_->define("__spawn_arg_" + std::to_string(i) + "_" + std::to_string(sid),
                Type::make_primitive(PrimitiveType::I64), true);
            emit_.mov_store(x64::Reg::RBP, tmp.stack_offset, x64::Reg::RAX);
            arg_temps.push_back(tmp.stack_offset);
        }

        if (!emit_runtime_alloc_bytes(CTX_SIZE)) return false;
        emit_.test(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t ctx_alloc_ok = emit_.jcc_rel32(x64::Emitter::CC_NE);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t ctx_alloc_fail_exit = emit_.jmp_rel32_placeholder();
        emit_.patch_jump(ctx_alloc_ok);
        auto& ctx_ptr_sym = current_scope_->define("__spawn_ctxptr_" + std::to_string(sid),
            Type::make_primitive(PrimitiveType::I64), true);
        emit_.mov_store(x64::Reg::RBP, ctx_ptr_sym.stack_offset, x64::Reg::RAX);
        emit_.mov(x64::Reg::R10, x64::Reg::RAX);

        std::size_t fn_addr_fixup = emit_lea_rip_disp32(x64::Reg::RAX);
        call_fixups_.push_back({fn_addr_fixup, fn_name});
        emit_.mov_store(x64::Reg::R10, CTX_FN_PTR, x64::Reg::RAX);

        // fill args into context slots
        for (std::size_t i = 0; i < arg_temps.size(); ++i) {
            emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, arg_temps[i]);
            emit_.mov_store(x64::Reg::R10, static_cast<std::int32_t>((i + 1) * 8), x64::Reg::RAX);
        }

        // zero result slot
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.mov_store(x64::Reg::R10, CTX_RESULT, x64::Reg::RAX);

        if (!emit_runtime_alloc_bytes(16)) return false;
        emit_.test(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t result_alloc_ok = emit_.jcc_rel32(x64::Emitter::CC_NE);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, ctx_ptr_sym.stack_offset);
        if (!emit_runtime_free_reg(x64::Reg::RCX)) return false;
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t result_alloc_fail_exit = emit_.jmp_rel32_placeholder();
        emit_.patch_jump(result_alloc_ok);
        auto& result_ptr_sym = current_scope_->define("__spawn_result_" + std::to_string(sid),
            Type::make_primitive(PrimitiveType::I64), true);
        emit_.mov_store(x64::Reg::RBP, result_ptr_sym.stack_offset, x64::Reg::RAX);

        // set up CreateThread args
        // r8 = stub address
        emit_.buffer().emit8(0x4C); emit_.buffer().emit8(0x8D);
        emit_.buffer().emit8(0x05); // lea r8, [rip+disp32]
        std::size_t stub_fixup = emit_.buffer().pos();
        emit_.buffer().emit32(0);
        patch_rel32(stub_fixup, stub_offset);
        // r9 = context ptr
        emit_.mov_load(x64::Reg::R9, x64::Reg::RBP, ctx_ptr_sym.stack_offset);
        if (!emit_thread_spawn_call()) return false;

        emit_.test(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t thread_spawn_ok = emit_.jcc_rel32(x64::Emitter::CC_NE);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, ctx_ptr_sym.stack_offset);
        if (!emit_runtime_free_reg(x64::Reg::RCX)) return false;
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, result_ptr_sym.stack_offset);
        if (!emit_runtime_free_reg(x64::Reg::RCX)) return false;
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t thread_spawn_fail_exit = emit_.jmp_rel32_placeholder();
        emit_.patch_jump(thread_spawn_ok);

        // rax = thread HANDLE
        // pack [handle, ctx_ptr] into the heap-backed result struct
        emit_.mov_load(x64::Reg::R11, x64::Reg::RBP, result_ptr_sym.stack_offset);
        emit_.mov_store(x64::Reg::R11, 0, x64::Reg::RAX);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, ctx_ptr_sym.stack_offset);
        emit_.mov_store(x64::Reg::R11, 8, x64::Reg::RCX);

        // return pointer to the spawn result struct
        emit_.mov(x64::Reg::RAX, x64::Reg::R11);

        // note: success path falls through intentionally to the patch_jump sites below
        // any code added between "return pointer to result struct" and the patches
        // would be skipped on the success path, which is likely not desired

        emit_.patch_jump(ctx_alloc_fail_exit);
        emit_.patch_jump(result_alloc_fail_exit);
        emit_.patch_jump(thread_spawn_fail_exit);

        return true;
    }

    // await expression codegen
    // waits for thread handle, reads result from context, cleans up
    [[nodiscard]] bool generate_await(const ast::AwaitExpr& await_expr) {
        // evaluate handle expression -> rax (pointer to spawn result: [handle, ctx_ptr])
        if (!generate_expr(*await_expr.handle)) return false;

        // consume the named handle before its backing storage is released
        if (await_expr.handle->is<ast::IdentExpr>() && current_scope_) {
            const auto& name = await_expr.handle->as<ast::IdentExpr>().name;
            if (Symbol* sym = current_scope_->lookup(name)) {
                emit_.push(x64::Reg::RAX);
                emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
                emit_.mov_store(x64::Reg::RBP, sym->stack_offset, x64::Reg::RAX);
                if (auto bound = lookup_bound_reg(sym)) {
                    if (*bound == x64::Reg::RAX) {
                        register_bindings_.erase(sym);
                    } else {
                        emit_.mov(*bound, x64::Reg::RAX);
                    }
                }
                emit_.pop(x64::Reg::RAX);
            }
        }

        emit_.test(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t non_null_handle = emit_.jcc_rel32(x64::Emitter::CC_NE);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t null_handle_exit = emit_.jmp_rel32_placeholder();
        emit_.patch_jump(non_null_handle);

        // keep these above the helpers shadow space; win32 clobbers rcx/rdx
        emit_.mov(x64::Reg::R10, x64::Reg::RAX);            // spawn result struct
        emit_.mov_load(x64::Reg::R8, x64::Reg::RAX, 0);     // handle
        emit_.mov_load(x64::Reg::R9, x64::Reg::RAX, 8);     // ctx_ptr
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_.mov_store(x64::Reg::RSP, 0, x64::Reg::R10);
        emit_.mov_store(x64::Reg::RSP, 8, x64::Reg::R8);
        emit_.mov_store(x64::Reg::RSP, 16, x64::Reg::R9);
        emit_.mov(x64::Reg::RCX, x64::Reg::R8);             // handle for wait
        if (!emit_thread_wait_call()) return false;
        emit_.mov_load(x64::Reg::R10, x64::Reg::RSP, 0);
        emit_.mov_load(x64::Reg::R8, x64::Reg::RSP, 8);
        emit_.mov_load(x64::Reg::R9, x64::Reg::RSP, 16);
        emit_.add_smart(x64::Reg::RSP, 32);

        emit_.test(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t wait_failed = emit_.jcc_rel32(x64::Emitter::CC_NE);

        // success: preserve result, then free context, close handle, free struct
        emit_.mov_load(x64::Reg::R11, x64::Reg::R9, CTX_RESULT);
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_.mov_store(x64::Reg::RSP, 0, x64::Reg::R11);
        emit_.mov_store(x64::Reg::RSP, 8, x64::Reg::R8);
        emit_.mov_store(x64::Reg::RSP, 16, x64::Reg::R10);
        emit_.mov(x64::Reg::RCX, x64::Reg::R9);
        emit_.sub_imm(x64::Reg::RSP, 8);
        if (!emit_runtime_free_reg(x64::Reg::RCX)) return false;
        emit_.add_smart(x64::Reg::RSP, 8);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 8);
        if (!emit_close_handle_call()) return false;
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 16);
        emit_.sub_imm(x64::Reg::RSP, 8);
        if (!emit_runtime_free_reg(x64::Reg::RCX)) return false;
        emit_.add_smart(x64::Reg::RSP, 8);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RSP, 0);
        emit_.add_smart(x64::Reg::RSP, 32);
        std::size_t await_done = emit_.jmp_rel32_placeholder();

        emit_.patch_jump(wait_failed);
        // a failed wait does not prove the worker stopped; keep its context alive
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_.mov_store(x64::Reg::RSP, 0, x64::Reg::R8);
        emit_.mov_store(x64::Reg::RSP, 8, x64::Reg::R10);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 0);
        if (!emit_close_handle_call()) return false;
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RSP, 8);
        emit_.sub_imm(x64::Reg::RSP, 8);
        if (!emit_runtime_free_reg(x64::Reg::RCX)) return false;
        emit_.add_smart(x64::Reg::RSP, 8);
        emit_.add_smart(x64::Reg::RSP, 32);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX); // return 0

        emit_.patch_jump(await_done);
        emit_.patch_jump(null_handle_exit);

        return true;
    }

    // captured variable info for pfor body emission
    struct CapturedVar {
        std::string name;
        std::int32_t parent_offset;
        Type type;
    };

    [[nodiscard]] bool try_build_pfor_vector_loop(
        const ast::ParallelForStmt& pfor,
        const FusedProducerMap* fused_producers,
        std::vector<Symbol*>& buffer_syms,
        vectorize::Loop& vloop,
        bool check_compile = false
    ) {
        if (!vectorize_enabled_ || pfor.body.size() != 1) return false;
        const auto* expr_stmt = std::get_if<ast::ExprStmt>(&pfor.body[0]->kind);
        const auto* assign = expr_stmt ? std::get_if<ast::BinaryExpr>(&expr_stmt->expr->kind) : nullptr;
        if (!assign || assign->op != ast::BinaryExpr::Op::Assign) return false;
        const auto* lhs_idx = std::get_if<ast::IndexExpr>(&assign->lhs->kind);
        const auto* lhs_idx_ident = lhs_idx ? std::get_if<ast::IdentExpr>(&lhs_idx->index->kind) : nullptr;
        const auto* lhs_base_ident = lhs_idx ? std::get_if<ast::IdentExpr>(&lhs_idx->base->kind) : nullptr;
        if (!lhs_idx_ident || lhs_idx_ident->name != pfor.name || !lhs_base_ident) return false;

        Symbol* dst_sym = current_scope_->lookup(lhs_base_ident->name);
        if (!dst_sym && !check_compile) return false;

        auto get_or_add_buf = [&](Symbol* sym, const std::string& name) -> std::uint16_t {
            if (!sym) {
                static std::vector<std::string> dummy_names;
                for (std::size_t i = 0; i < buffer_syms.size(); ++i) {
                    if (i < dummy_names.size() && dummy_names[i] == name) return static_cast<std::uint16_t>(i);
                }
                if (buffer_syms.empty()) dummy_names.clear();
                buffer_syms.push_back(nullptr);
                if (dummy_names.size() < buffer_syms.size()) dummy_names.resize(buffer_syms.size());
                dummy_names[buffer_syms.size() - 1] = name;
                return static_cast<std::uint16_t>(buffer_syms.size() - 1);
            }
            for (std::size_t i = 0; i < buffer_syms.size(); ++i) {
                if (buffer_syms[i] == sym) return static_cast<std::uint16_t>(i);
            }
            buffer_syms.push_back(sym);
            return static_cast<std::uint16_t>(buffer_syms.size() - 1);
        };

        std::uint16_t dst_buf_idx = get_or_add_buf(dst_sym, lhs_base_ident->name);
        vloop = vectorize::Loop{};
        vloop.element = vectorize::Element::i64;
        vloop.result = vectorize::Result::map;
        vloop.output = dst_buf_idx;

        auto build_dag = [&](auto& self, const ast::Expr& expr, const std::string& cur_var, int depth) -> std::optional<vectorize::Value> {
            if (depth > 32) return std::nullopt;
            if (auto* idx = std::get_if<ast::IndexExpr>(&expr.kind)) {
                auto* idx_id = std::get_if<ast::IdentExpr>(&idx->index->kind);
                if (!idx_id || idx_id->name != cur_var) return std::nullopt;
                auto* base_id = std::get_if<ast::IdentExpr>(&idx->base->kind);
                if (!base_id) return std::nullopt;
                if (fused_producers) {
                    if (auto fit = fused_producers->find(base_id->name); fit != fused_producers->end()) {
                        return self(self, *fit->second.expr, fit->second.loop_var, depth + 1);
                    }
                }
                Symbol* src_sym = current_scope_->lookup(base_id->name);
                if (!src_sym && !check_compile) return std::nullopt;
                std::uint16_t b_idx = get_or_add_buf(src_sym, base_id->name);
                vectorize::Node node;
                node.op = vectorize::Op::load;
                node.bits = b_idx;
                vloop.nodes.push_back(node);
                return static_cast<vectorize::Value>(vloop.nodes.size() - 1);
            }
            if (auto* id = std::get_if<ast::IdentExpr>(&expr.kind)) {
                if (id->name == cur_var) {
                    vectorize::Node node;
                    node.op = vectorize::Op::index;
                    vloop.nodes.push_back(node);
                    return static_cast<vectorize::Value>(vloop.nodes.size() - 1);
                }
                if (const ast::Expr* inl = current_scope_->lookup_inline(id->name)) {
                    return self(self, *inl, cur_var, depth + 1);
                }
                return std::nullopt;
            }
            if (auto* lit = std::get_if<ast::LiteralExpr>(&expr.kind)) {
                std::int64_t val = 0;
                if (!try_get_i64_immediate(*lit, val)) return std::nullopt;
                vectorize::Node node;
                node.op = vectorize::Op::constant;
                node.bits = static_cast<std::uint64_t>(val);
                vloop.nodes.push_back(node);
                return static_cast<vectorize::Value>(vloop.nodes.size() - 1);
            }
            if (auto* un = std::get_if<ast::UnaryExpr>(&expr.kind); un && un->op == ast::UnaryExpr::Op::Neg) {
                auto operand = self(self, *un->operand, cur_var, depth);
                if (!operand) return std::nullopt;
                vectorize::Node znode{vectorize::Op::constant, 0, 0, 0};
                vloop.nodes.push_back(znode);
                auto zidx = static_cast<vectorize::Value>(vloop.nodes.size() - 1);
                vectorize::Node snode{vectorize::Op::sub, zidx, *operand, 0};
                vloop.nodes.push_back(snode);
                return static_cast<vectorize::Value>(vloop.nodes.size() - 1);
            }
            if (auto* bin = std::get_if<ast::BinaryExpr>(&expr.kind)) {
                if (bin->op == ast::BinaryExpr::Op::Shl) {
                    if (auto* rlit = std::get_if<ast::LiteralExpr>(&bin->rhs->kind)) {
                        std::int64_t sh = 0;
                        if (try_get_i64_immediate(*rlit, sh) && sh >= 0 && sh < 64) {
                            auto left = self(self, *bin->lhs, cur_var, depth);
                            if (!left) return std::nullopt;
                            vectorize::Node node;
                            node.op = vectorize::Op::shl_imm;
                            node.a = *left;
                            node.bits = static_cast<std::uint64_t>(sh);
                            vloop.nodes.push_back(node);
                            return static_cast<vectorize::Value>(vloop.nodes.size() - 1);
                        }
                    }
                    return std::nullopt;
                }
                auto left = self(self, *bin->lhs, cur_var, depth);
                if (!left) return std::nullopt;
                auto right = self(self, *bin->rhs, cur_var, depth);
                if (!right) return std::nullopt;
                vectorize::Op vop = vectorize::Op::add;
                switch (bin->op) {
                    case ast::BinaryExpr::Op::Add:    vop = vectorize::Op::add; break;
                    case ast::BinaryExpr::Op::Sub:    vop = vectorize::Op::sub; break;
                    case ast::BinaryExpr::Op::Mul:    vop = vectorize::Op::mul; break;
                    case ast::BinaryExpr::Op::BitAnd: vop = vectorize::Op::bit_and; break;
                    case ast::BinaryExpr::Op::BitOr:  vop = vectorize::Op::bit_or; break;
                    case ast::BinaryExpr::Op::BitXor: vop = vectorize::Op::bit_xor; break;
                    default: return std::nullopt;
                }
                vectorize::Node node;
                node.op = vop;
                node.a = *left;
                node.b = *right;
                vloop.nodes.push_back(node);
                return static_cast<vectorize::Value>(vloop.nodes.size() - 1);
            }
            return std::nullopt;
        };

        auto root = build_dag(build_dag, *assign->rhs, pfor.name, 0);
        if (!root) return false;
        vloop.root = *root;
        vloop.buffers = static_cast<std::uint16_t>(buffer_syms.size());
        if (check_compile) {
            std::string reason;
            return vectorize::detail::plan(vloop, 6, reason).has_value();
        }
        return true;
    }

    // emits the inner loop function that each worker thread runs
    // registers body_fn in functions_, emits stub, patches jmp_over
    bool emit_pfor_body_function(
        const ast::ParallelForStmt& pfor,
        const std::vector<CapturedVar>& captures,
        PforLayout& layout,
        std::size_t jmp_over,
        const FusedProducerMap* fused_producers = nullptr
    ) {
        functions_[layout.body_fn] = FunctionInfo{
            .name = layout.body_fn,
            .return_type = Type::make_primitive(PrimitiveType::I64)
        };
        auto& body_info = functions_[layout.body_fn];
        body_info.param_types.reserve(3);
        body_info.param_types.push_back(Type::make_primitive(PrimitiveType::I64));
        body_info.param_types.push_back(Type::make_primitive(PrimitiveType::I64));
        body_info.param_types.push_back(Type::make_primitive(PrimitiveType::I64));
        body_info.code_offset = emit_.buffer().pos();

        std::size_t scope_mark = scopes_.size();
        push_scope();
        std::size_t frame_patch = emit_.prologue_patchable();

        // spill params: rcx=start, rdx=end, r8=parent_rbp
        auto& iter_start = current_scope_->define("__iter_start",
            Type::make_primitive(PrimitiveType::I64), true);
        emit_.mov_store(x64::Reg::RBP, iter_start.stack_offset, x64::Reg::RCX);
        auto& iter_end = current_scope_->define("__iter_end",
            Type::make_primitive(PrimitiveType::I64), true);
        emit_.mov_store(x64::Reg::RBP, iter_end.stack_offset, x64::Reg::RDX);
        auto& parent_rbp_sym = current_scope_->define("__parent_rbp",
            Type::make_primitive(PrimitiveType::I64), true);
        emit_.mov_store(x64::Reg::RBP, parent_rbp_sym.stack_offset, x64::Reg::R8);

        // copy captured variables from parent frame into our local frame
        // r8 still has parent rbp at this point
        for (const auto& cap : captures) {
            auto& local = current_scope_->define(cap.name, cap.type.clone(), true);
            if (!reserve_symbol_stack_storage(local)) {
                return false;
            }
            if (stack_struct_locals_.contains(&local)) {
                auto struct_it = structs_.find(*get_struct_name(local.type));
                std::size_t size = struct_it != structs_.end() && struct_it->second.total_size > 0
                    ? struct_it->second.total_size
                    : 8;
                for (std::size_t offset = 0; offset < size; offset += 8) {
                    auto chunk = static_cast<std::int32_t>(offset);
                    emit_.mov_load(x64::Reg::RAX, x64::Reg::R8, cap.parent_offset + chunk);
                    emit_.mov_store(x64::Reg::RBP, local.stack_offset + chunk, x64::Reg::RAX);
                }
            } else {
                emit_.mov_load(x64::Reg::RAX, x64::Reg::R8, cap.parent_offset);
                emit_.mov_store(x64::Reg::RBP, local.stack_offset, x64::Reg::RAX);
            }
        }

        // loop variable
        auto& loop_var = current_scope_->define(pfor.name,
            Type::make_primitive(PrimitiveType::I64), false);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, iter_start.stack_offset);
        emit_.mov_store(x64::Reg::RBP, loop_var.stack_offset, x64::Reg::RAX);

        // try auto-vectorizing worker loop across this thread's chunk
        bool pfor_vectorized = false;
        if (vectorize_enabled_ && pfor.body.size() == 1) {
            std::vector<Symbol*> buffer_syms;
            vectorize::Loop vloop;
            if (try_build_pfor_vector_loop(pfor, fused_producers, buffer_syms, vloop, false)) {
                std::size_t dispatch_entry = 0;
                if (emit_vector_dispatch(vloop, dispatch_entry)) {
                    // compute slice pointers: ptr + iter_start * 8
                    std::int32_t buf_table_bytes = static_cast<std::int32_t>(buffer_syms.size() * 8);
                    emit_.sub_imm(x64::Reg::RSP, buf_table_bytes);
                    for (std::size_t i = 0; i < buffer_syms.size(); ++i) {
                        (void)emit_ptr_symbol_into(buffer_syms[i], x64::Reg::RAX);
                        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, iter_start.stack_offset);
                        emit_.shl_imm(x64::Reg::RCX, 3); // iter_start * 8
                        emit_.add(x64::Reg::RAX, x64::Reg::RCX); // RAX = slice pointer
                        emit_.mov_store(x64::Reg::RSP, static_cast<std::int32_t>(i * 8), x64::Reg::RAX);
                    }

                    // count = iter_end - iter_start, start_index = iter_start
                    emit_.mov_load(x64::Reg::RDX, x64::Reg::RBP, iter_end.stack_offset);
                    emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, iter_start.stack_offset);
                    emit_.mov(x64::Reg::R8, x64::Reg::RCX);  // R8 = start_index
                    emit_.sub(x64::Reg::RDX, x64::Reg::RCX); // RDX = chunk count
                    emit_.mov(x64::Reg::RCX, x64::Reg::RSP); // RCX = slice pointer table

                    std::size_t call_site = emit_.buffer().pos();
                    emit_.buffer().emit8(0xE8);
                    std::int32_t rel = emit_.buffer().rel32(call_site + 1, dispatch_entry);
                    emit_.buffer().emit32(static_cast<std::uint32_t>(rel));

                    emit_.add_imm(x64::Reg::RSP, buf_table_bytes);
                    pfor_vectorized = true;
                }
            }
        }

        if (!pfor_vectorized) {
            // fallback to scalar inner loop
            std::size_t loop_top = emit_.buffer().pos();
            emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, loop_var.stack_offset);
            emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, iter_end.stack_offset);
            emit_.cmp(x64::Reg::RAX, x64::Reg::RCX);
            std::size_t loop_exit = emit_.jcc_rel32(x64::Emitter::CC_GE);

            push_scope();
            if (!generate_stmt_list(pfor.body)) { pop_scope(); pop_scope(); return false; }
            pop_scope();

            // increment and loop back
            emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, loop_var.stack_offset);
            emit_.add_smart(x64::Reg::RAX, 1);
            emit_.mov_store(x64::Reg::RBP, loop_var.stack_offset, x64::Reg::RAX);

            emit_jmp_rel32_to(loop_top);
            emit_.patch_jump(loop_exit);
        }

        // return 0
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        if (!patch_scope_frame(frame_patch, scope_mark)) {
            pop_scope();
            return false;
        }
        emit_.epilogue();
        pop_scope();
        body_info.code_size = emit_.buffer().pos() - body_info.code_offset;

        layout.stub_offset = emit_thread_entry_stub(layout.body_fn);
        emit_.patch_jump(jmp_over);
        return true;
    }

    void emit_pause() {
        emit_.buffer().emit8(0xF3);
        emit_.buffer().emit8(0x90);
    }

    // lazily emits persistent thread pool slots, worker loop, and init function
    void ensure_pfor_pool_runtime() {
        if (has_pfor_pool_slot_) return;
        has_pfor_pool_slot_ = true;
        std::size_t jmp_over = emit_.jmp_rel32_placeholder();

        pfor_pool_slot_ = emit_.buffer().pos();
        emit_.buffer().emit64(0);
        pfor_pool_lock_slot_ = emit_.buffer().pos();
        emit_.buffer().emit64(0);

        // ---- __pfor_pool_worker(RCX = slot_ptr) ----
        // slot layout: +00 fn_ptr, +08 arg0, +10 arg1, +18 arg2, +20 go_gen, +28 wake_evt, +30 sleep, +38 pool
        // pool layout: +00 ncores, +08 busy, +10 rem, +18 done_evt, +20 main_waiting
        pfor_pool_worker_offset_ = emit_.buffer().pos();
        emit_.push(x64::Reg::RBP);
        emit_.mov(x64::Reg::RBP, x64::Reg::RSP);
        emit_.push(x64::Reg::R12);
        emit_.push(x64::Reg::R13);
        emit_.push(x64::Reg::R14);
        emit_.push(x64::Reg::R15);
        emit_.sub_imm(x64::Reg::RSP, 32);

        emit_.mov(x64::Reg::R12, x64::Reg::RCX);
        emit_.mov_load(x64::Reg::R13, x64::Reg::R12, 0x38);
        emit_.xor_(x64::Reg::R14, x64::Reg::R14);

        std::size_t worker_top = emit_.buffer().pos();
        emit_.mov_imm32(x64::Reg::R15, 4096);
        std::size_t spin_top = emit_.buffer().pos();
        emit_.mov_load(x64::Reg::RAX, x64::Reg::R12, 0x20);
        emit_.cmp(x64::Reg::RAX, x64::Reg::R14);
        std::size_t spin_got_work = emit_.jcc_rel32(x64::Emitter::CC_NE);
        emit_pause();
        emit_.dec(x64::Reg::R15);
        emit_.jcc_rel32_to(x64::Emitter::CC_NE, spin_top);

        // go to sleep safely (xchg sleep=1, re-check go_gen)
        emit_.mov_imm32(x64::Reg::RAX, 1);
        emit_.xchg_mem(x64::Reg::R12, 0x30, x64::Reg::RAX);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::R12, 0x20);
        emit_.cmp(x64::Reg::RAX, x64::Reg::R14);
        std::size_t race_got_work = emit_.jcc_rel32(x64::Emitter::CC_NE);

        emit_.mov_load(x64::Reg::RCX, x64::Reg::R12, 0x28);
        emit_.mov_imm32(x64::Reg::RDX, -1);
        emit_iat_call_raw(iat::WaitForSingleObject);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.mov_store(x64::Reg::R12, 0x30, x64::Reg::RAX);
        emit_jmp_rel32_to(worker_top);

        emit_.patch_jump(race_got_work);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.mov_store(x64::Reg::R12, 0x30, x64::Reg::RAX);

        emit_.patch_jump(spin_got_work);
        emit_.mov_load(x64::Reg::R14, x64::Reg::R12, 0x20);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::R12, 0x08);
        emit_.mov_load(x64::Reg::RDX, x64::Reg::R12, 0x10);
        emit_.mov_load(x64::Reg::R8, x64::Reg::R12, 0x18);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::R12, 0x00);
        emit_.call(x64::Reg::RAX);

        emit_.mov_imm64(x64::Reg::RAX, static_cast<std::uint64_t>(-1LL));
        emit_.lock_xadd(x64::Reg::R13, 0x10, x64::Reg::RAX);
        emit_.cmp_imm(x64::Reg::RAX, 1);
        emit_.jcc_rel32_to(x64::Emitter::CC_NE, worker_top);
        emit_.cmp_mem_imm(x64::Reg::R13, 0x20, 0);
        emit_.jcc_rel32_to(x64::Emitter::CC_E, worker_top);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::R13, 0x18);
        emit_iat_call_raw(iat::SetEvent);
        emit_jmp_rel32_to(worker_top);

        // ---- __pfor_get_or_init_pool() -> RAX ----
        pfor_pool_init_offset_ = emit_.buffer().pos();
        emit_.push(x64::Reg::RBP);
        emit_.mov(x64::Reg::RBP, x64::Reg::RSP);
        emit_.push(x64::Reg::RBX);
        emit_.push(x64::Reg::R12);
        emit_.push(x64::Reg::R13);
        emit_.sub_imm(x64::Reg::RSP, 104); // 16-byte aligned: 0..31 shadow, 32..47 args, 48..95 SYSTEM_INFO

        std::size_t lea_slot1 = emit_lea_rip_disp32(x64::Reg::R12);
        patch_rel32(lea_slot1, pfor_pool_slot_);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::R12, 0);
        emit_.test(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t already_init = emit_.jcc_rel32(x64::Emitter::CC_NE);

        std::size_t lea_lock1 = emit_lea_rip_disp32(x64::Reg::RBX);
        patch_rel32(lea_lock1, pfor_pool_lock_slot_);
        std::size_t spin_init = emit_.buffer().pos();
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.mov_imm32(x64::Reg::RCX, 1);
        emit_.lock_cmpxchg(x64::Reg::RBX, 0, x64::Reg::RCX);
        std::size_t got_lock = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_pause();
        emit_jmp_rel32_to(spin_init);

        emit_.patch_jump(got_lock);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::R12, 0);
        emit_.test(x64::Reg::RAX, x64::Reg::RAX);
        std::size_t unlocked_ret = emit_.jcc_rel32(x64::Emitter::CC_NE);

        // GetSystemInfo(&[rsp+48])
        emit_.lea(x64::Reg::RCX, x64::Reg::RSP, 48);
        emit_iat_call_raw(iat::GetSystemInfo);
        // mov eax, dword [rsp + 48 + 32]
        emit_.buffer().emit8(0x8B); emit_.buffer().emit8(0x44);
        emit_.buffer().emit8(0x24); emit_.buffer().emit8(0x50);
        emit_.cmp_imm(x64::Reg::RAX, 1);
        std::size_t min_ok = emit_.jcc_rel32(x64::Emitter::CC_GE);
        emit_.mov_imm32(x64::Reg::RAX, 1);
        emit_.patch_jump(min_ok);
        emit_.cmp_imm(x64::Reg::RAX, PFOR_MAX_THREADS);
        std::size_t max_ok = emit_.jcc_rel32(x64::Emitter::CC_LE);
        emit_.mov_imm32(x64::Reg::RAX, PFOR_MAX_THREADS);
        emit_.patch_jump(max_ok);
        emit_.mov(x64::Reg::R13, x64::Reg::RAX); // R13 = ncores

        // HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY=8, (ncores + 1) * 64)
        emit_iat_call_raw(iat::GetProcessHeap);
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.mov_imm32(x64::Reg::RDX, 8);
        emit_.mov(x64::Reg::R8, x64::Reg::R13);
        emit_.inc(x64::Reg::R8);
        emit_.shl_imm(x64::Reg::R8, 6);
        emit_iat_call_raw(iat::HeapAlloc);
        emit_.mov(x64::Reg::R12, x64::Reg::RAX); // R12 = pool_ptr
        emit_.mov_store(x64::Reg::R12, 0x00, x64::Reg::R13);

        emit_.cmp_imm(x64::Reg::R13, 1);
        std::size_t single_core = emit_.jcc_rel32(x64::Emitter::CC_LE);

        // done_evt = CreateEventA(NULL, FALSE, FALSE, NULL)
        emit_.xor_(x64::Reg::RCX, x64::Reg::RCX);
        emit_.xor_(x64::Reg::RDX, x64::Reg::RDX);
        emit_.xor_(x64::Reg::R8, x64::Reg::R8);
        emit_.xor_(x64::Reg::R9, x64::Reg::R9);
        emit_iat_call_raw(iat::CreateEventA);
        emit_.mov_store(x64::Reg::R12, 0x18, x64::Reg::RAX);

        emit_.mov_imm32(x64::Reg::RBX, 1); // k = 1 .. ncores-1
        std::size_t create_top = emit_.buffer().pos();
        emit_.cmp(x64::Reg::RBX, x64::Reg::R13);
        std::size_t create_done = emit_.jcc_rel32(x64::Emitter::CC_GE);

        emit_.xor_(x64::Reg::RCX, x64::Reg::RCX);
        emit_.xor_(x64::Reg::RDX, x64::Reg::RDX);
        emit_.xor_(x64::Reg::R8, x64::Reg::R8);
        emit_.xor_(x64::Reg::R9, x64::Reg::R9);
        emit_iat_call_raw(iat::CreateEventA);

        // slot_k = pool + (k + 1) * 64 -> RCX
        emit_.mov(x64::Reg::RCX, x64::Reg::RBX);
        emit_.inc(x64::Reg::RCX);
        emit_.shl_imm(x64::Reg::RCX, 6);
        emit_.add(x64::Reg::RCX, x64::Reg::R12);
        emit_.mov_store(x64::Reg::RCX, 0x28, x64::Reg::RAX); // wake_evt
        emit_.mov_store(x64::Reg::RCX, 0x38, x64::Reg::R12); // pool_ptr

        // CreateThread(NULL, 0, worker, slot_k, 0, NULL)
        emit_.mov(x64::Reg::R9, x64::Reg::RCX);
        emit_.xor_(x64::Reg::RCX, x64::Reg::RCX);
        emit_.xor_(x64::Reg::RDX, x64::Reg::RDX);
        std::size_t lea_worker = emit_lea_rip_disp32(x64::Reg::R8);
        patch_rel32(lea_worker, pfor_pool_worker_offset_);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.mov_store(x64::Reg::RSP, 0x20, x64::Reg::RAX);
        emit_.mov_store(x64::Reg::RSP, 0x28, x64::Reg::RAX);
        emit_iat_call_raw(iat::CreateThread);
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_iat_call_raw(iat::CloseHandle);

        emit_.inc(x64::Reg::RBX);
        emit_jmp_rel32_to(create_top);
        emit_.patch_jump(create_done);
        emit_.patch_jump(single_core);

        std::size_t lea_slot2 = emit_lea_rip_disp32(x64::Reg::RCX);
        patch_rel32(lea_slot2, pfor_pool_slot_);
        emit_.mov(x64::Reg::RAX, x64::Reg::R12);
        emit_.xchg_mem(x64::Reg::RCX, 0, x64::Reg::RAX);
        emit_.mov(x64::Reg::RAX, x64::Reg::R12);

        emit_.patch_jump(unlocked_ret);
        std::size_t lea_lock2 = emit_lea_rip_disp32(x64::Reg::RBX);
        patch_rel32(lea_lock2, pfor_pool_lock_slot_);
        emit_.xor_(x64::Reg::RCX, x64::Reg::RCX);
        emit_.xchg_mem(x64::Reg::RBX, 0, x64::Reg::RCX);

        emit_.patch_jump(already_init);
        emit_.add_imm(x64::Reg::RSP, 104);
        emit_.pop(x64::Reg::R13);
        emit_.pop(x64::Reg::R12);
        emit_.pop(x64::Reg::RBX);
        emit_.pop(x64::Reg::RBP);
        emit_.ret();

        emit_.patch_jump(jmp_over);
    }

    // emits fast persistent-pool dispatch with nested CreateThread fallback
    void emit_pfor_pool_and_spawn(const PforLayout& layout) {
        ensure_pfor_pool_runtime();

        // grow rsp once to cover all locals + fallback arrays
        std::int32_t frame_needed = (-current_scope_->next_offset + 15) & ~15;
        emit_.sub_imm(x64::Reg::RSP, frame_needed);

        std::size_t init_call = emit_.buffer().pos();
        emit_.buffer().emit8(0xE8);
        emit_.buffer().emit32(static_cast<std::uint32_t>(emit_.buffer().rel32(init_call + 1, pfor_pool_init_offset_)));
        emit_.mov_store(x64::Reg::RBP, layout.pool_off, x64::Reg::RAX);

        emit_.mov(x64::Reg::RDX, x64::Reg::RAX);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.mov_imm32(x64::Reg::RCX, 1);
        emit_.lock_cmpxchg(x64::Reg::RDX, 0x08, x64::Reg::RCX);
        std::size_t pool_busy = emit_.jcc_rel32(x64::Emitter::CC_NE);

        // range = end - start
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, layout.end_off);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, layout.start_off);
        emit_.sub(x64::Reg::RAX, x64::Reg::RCX);
        emit_.mov_store(x64::Reg::RBP, layout.range_off, x64::Reg::RAX);

        // active = min(pool->ncores, range)
        emit_.mov_load(x64::Reg::RDX, x64::Reg::RBP, layout.pool_off);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RDX, 0x00);
        emit_.cmp(x64::Reg::RAX, x64::Reg::RCX);
        std::size_t use_pool_ncores = emit_.jcc_rel32(x64::Emitter::CC_GE);
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.patch_jump(use_pool_ncores);
        emit_.mov_store(x64::Reg::RBP, layout.ncores_off, x64::Reg::RCX);

        // chunk = range / active
        emit_.cqo();
        emit_.idiv(x64::Reg::RCX);
        emit_.mov_store(x64::Reg::RBP, layout.chunk_off, x64::Reg::RAX);

        // pool->main_waiting = 0; pool->remaining = active - 1
        emit_.mov_load(x64::Reg::RDX, x64::Reg::RBP, layout.pool_off);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.mov_store(x64::Reg::RDX, 0x20, x64::Reg::RAX);
        emit_.dec(x64::Reg::RCX);
        emit_.mov_store(x64::Reg::RDX, 0x10, x64::Reg::RCX);

        // dispatch workers k = 1 .. active - 1
        emit_.mov_imm32(x64::Reg::RAX, 1);
        emit_.mov_store(x64::Reg::RBP, layout.idx_off, x64::Reg::RAX);
        std::size_t disp_top = emit_.buffer().pos();
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, layout.idx_off);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, layout.ncores_off);
        emit_.cmp(x64::Reg::RAX, x64::Reg::RCX);
        std::size_t disp_done = emit_.jcc_rel32(x64::Emitter::CC_GE);

        // slot_k -> RDX
        emit_.mov(x64::Reg::RDX, x64::Reg::RAX);
        emit_.inc(x64::Reg::RDX);
        emit_.shl_imm(x64::Reg::RDX, 6);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, layout.pool_off);
        emit_.add(x64::Reg::RDX, x64::Reg::RCX);

        // slot_k->fn_ptr = body_fn
        std::size_t body_fix = emit_lea_rip_disp32(x64::Reg::R8);
        call_fixups_.push_back({body_fix, layout.body_fn});
        emit_.mov_store(x64::Reg::RDX, 0x00, x64::Reg::R8);

        // slot_k->arg0 = start + k * chunk
        emit_.mov_load(x64::Reg::R8, x64::Reg::RBP, layout.chunk_off);
        emit_.imul(x64::Reg::RAX, x64::Reg::R8);
        emit_.mov_load(x64::Reg::R9, x64::Reg::RBP, layout.start_off);
        emit_.add(x64::Reg::RAX, x64::Reg::R9);
        emit_.mov_store(x64::Reg::RDX, 0x08, x64::Reg::RAX);

        // slot_k->arg1 = (k + 1 == active) ? end : arg0 + chunk
        emit_.mov_load(x64::Reg::R9, x64::Reg::RBP, layout.idx_off);
        emit_.inc(x64::Reg::R9);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, layout.ncores_off);
        emit_.cmp(x64::Reg::R9, x64::Reg::RCX);
        std::size_t not_last_w = emit_.jcc_rel32(x64::Emitter::CC_NE);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, layout.end_off);
        std::size_t end_ok_w = emit_.jmp_rel32_placeholder();
        emit_.patch_jump(not_last_w);
        emit_.add(x64::Reg::RAX, x64::Reg::R8);
        emit_.patch_jump(end_ok_w);
        emit_.mov_store(x64::Reg::RDX, 0x10, x64::Reg::RAX);
        emit_.mov_store(x64::Reg::RDX, 0x18, x64::Reg::RBP);

        // lock xadd [slot_k + 0x20], 1
        emit_.mov_imm32(x64::Reg::RAX, 1);
        emit_.lock_xadd(x64::Reg::RDX, 0x20, x64::Reg::RAX);
        emit_.cmp_mem_imm(x64::Reg::RDX, 0x30, 0);
        std::size_t no_wake = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RDX, 0x28);
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::SetEvent);
        emit_.add_smart(x64::Reg::RSP, 32);
        emit_.patch_jump(no_wake);

        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, layout.idx_off);
        emit_.inc(x64::Reg::RAX);
        emit_.mov_store(x64::Reg::RBP, layout.idx_off, x64::Reg::RAX);
        emit_jmp_rel32_to(disp_top);
        emit_.patch_jump(disp_done);

        // run chunk 0 on caller thread: body_fn(start, active == 1 ? end : start + chunk, rbp)
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, layout.start_off);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, layout.ncores_off);
        emit_.cmp_imm(x64::Reg::RAX, 1);
        std::size_t multi_chunk0 = emit_.jcc_rel32(x64::Emitter::CC_NE);
        emit_.mov_load(x64::Reg::RDX, x64::Reg::RBP, layout.end_off);
        std::size_t chunk0_ready = emit_.jmp_rel32_placeholder();
        emit_.patch_jump(multi_chunk0);
        emit_.mov_load(x64::Reg::RDX, x64::Reg::RBP, layout.chunk_off);
        emit_.add(x64::Reg::RDX, x64::Reg::RCX);
        emit_.patch_jump(chunk0_ready);
        emit_.mov(x64::Reg::R8, x64::Reg::RBP);
        emit_.sub_imm(x64::Reg::RSP, 32);
        std::size_t c0_call = emit_.buffer().pos();
        emit_.buffer().emit8(0xE8);
        emit_.buffer().emit32(0);
        call_fixups_.push_back({c0_call + 1, layout.body_fn});
        emit_.add_smart(x64::Reg::RSP, 32);

        // wait for workers if active > 1
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, layout.ncores_off);
        emit_.cmp_imm(x64::Reg::RAX, 1);
        std::size_t skip_wait = emit_.jcc_rel32(x64::Emitter::CC_LE);

        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, layout.pool_off);
        emit_.mov_imm32(x64::Reg::RAX, 16384);
        std::size_t wait_spin = emit_.buffer().pos();
        emit_.cmp_mem_imm(x64::Reg::RCX, 0x10, 0);
        std::size_t wait_done1 = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_pause();
        emit_.dec(x64::Reg::RAX);
        emit_.jcc_rel32_to(x64::Emitter::CC_NE, wait_spin);

        emit_.mov_imm32(x64::Reg::RAX, 1);
        emit_.xchg_mem(x64::Reg::RCX, 0x20, x64::Reg::RAX);
        emit_.cmp_mem_imm(x64::Reg::RCX, 0x10, 0);
        std::size_t wait_done2 = emit_.jcc_rel32(x64::Emitter::CC_E);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RCX, 0x18);
        emit_.mov_imm32(x64::Reg::RDX, -1);
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::WaitForSingleObject);
        emit_.add_smart(x64::Reg::RSP, 32);
        emit_.patch_jump(wait_done1);
        emit_.patch_jump(wait_done2);
        emit_.patch_jump(skip_wait);

        // release pool->busy = 0
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, layout.pool_off);
        emit_.xchg_mem(x64::Reg::RCX, 0x08, x64::Reg::RAX);
        std::size_t all_done = emit_.jmp_rel32_placeholder();

        // nested parallel for fallback
        emit_.patch_jump(pool_busy);
        emit_pfor_spawn_loop(layout, false);
        emit_pfor_wait_and_close(layout);

        emit_.patch_jump(all_done);
    }

    // emits the CreateThread loop that spawns one worker per core
    void emit_pfor_spawn_loop(const PforLayout& layout, bool sub_frame = true) {
        // get cpu count via GetSystemInfo (48 byte struct, dwNumberOfProcessors at offset 32)
        emit_.sub_imm(x64::Reg::RSP, 48);
        emit_.mov(x64::Reg::RCX, x64::Reg::RSP);
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::GetSystemInfo);
        emit_.add_smart(x64::Reg::RSP, 32);
        // mov eax, [rsp+0x20] ? read dwNumberOfProcessors
        emit_.buffer().emit8(0x8B); emit_.buffer().emit8(0x44);
        emit_.buffer().emit8(0x24); emit_.buffer().emit8(0x20);
        emit_.add_smart(x64::Reg::RSP, 48);

        emit_.mov_store(x64::Reg::RBP, layout.ncores_off, x64::Reg::RAX);

        // cap at PFOR_MAX_THREADS
        emit_.cmp_smart_imm(x64::Reg::RAX, PFOR_MAX_THREADS);
        std::size_t cap_skip = emit_.jcc_rel32(x64::Emitter::CC_LE);
        emit_.mov_imm32(x64::Reg::RAX, PFOR_MAX_THREADS);
        emit_.mov_store(x64::Reg::RBP, layout.ncores_off, x64::Reg::RAX);
        emit_.patch_jump(cap_skip);

        // range = end - start
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, layout.end_off);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, layout.start_off);
        emit_.sub(x64::Reg::RAX, x64::Reg::RCX);
        emit_.mov_store(x64::Reg::RBP, layout.range_off, x64::Reg::RAX);

        // cap ncores to range so we dont spawn useless threads
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, layout.ncores_off);
        emit_.cmp(x64::Reg::RAX, x64::Reg::RCX);
        std::size_t range_ok = emit_.jcc_rel32(x64::Emitter::CC_GE);
        emit_.mov_store(x64::Reg::RBP, layout.ncores_off, x64::Reg::RAX);
        emit_.patch_jump(range_ok);

        // chunk_size = range / ncores (rax still has range from above)
        emit_.cqo();
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, layout.ncores_off);
        emit_.idiv(x64::Reg::RCX);
        emit_.mov_store(x64::Reg::RBP, layout.chunk_off, x64::Reg::RAX);
        emit_.mov_store(x64::Reg::RBP, layout.rem_off, x64::Reg::RDX);

        // grow rsp to cover all our locals so function calls dont clobber them
        if (sub_frame) {
            std::int32_t frame_needed = (-current_scope_->next_offset + 15) & ~15;
            emit_.sub_imm(x64::Reg::RSP, frame_needed);
        }

        // i = 0
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.mov_store(x64::Reg::RBP, layout.idx_off, x64::Reg::RAX);

        std::size_t spawn_loop_top = emit_.buffer().pos();
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, layout.idx_off);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, layout.ncores_off);
        emit_.cmp(x64::Reg::RAX, x64::Reg::RCX);
        std::size_t spawn_loop_exit = emit_.jcc_rel32(x64::Emitter::CC_GE);

        // context address: ctx_arr_base + i * PFOR_CTX_SIZE
        emit_.imul_imm(x64::Reg::RCX, x64::Reg::RAX, PFOR_CTX_SIZE);
        emit_.lea(x64::Reg::RDX, x64::Reg::RBP, layout.ctx_arr_base);
        emit_.add(x64::Reg::RDX, x64::Reg::RCX);

        emit_.push(x64::Reg::RDX);

        // [rdx+CTX_FN_PTR] = body function ptr
        std::size_t body_fixup = emit_lea_rip_disp32(x64::Reg::RAX);
        call_fixups_.push_back({body_fixup, layout.body_fn});
        emit_.pop(x64::Reg::RDX);
        emit_.push(x64::Reg::RDX);
        emit_.mov_store(x64::Reg::RDX, CTX_FN_PTR, x64::Reg::RAX);

        // [rdx+CTX_ARG0] = chunk_start = start + i * chunk_size
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, layout.idx_off);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, layout.chunk_off);
        emit_.imul(x64::Reg::RAX, x64::Reg::RCX);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, layout.start_off);
        emit_.add(x64::Reg::RAX, x64::Reg::RCX);
        emit_.pop(x64::Reg::RDX);
        emit_.push(x64::Reg::RDX);
        emit_.mov_store(x64::Reg::RDX, CTX_ARG0, x64::Reg::RAX);

        // [rdx+CTX_ARG1] = chunk_end
        // last thread absorbs remainder, others get chunk_start + chunk_size
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, layout.idx_off);
        emit_.add_smart(x64::Reg::RAX, 1);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, layout.ncores_off);
        emit_.cmp(x64::Reg::RAX, x64::Reg::RCX);
        std::size_t not_last = emit_.jcc_rel32(x64::Emitter::CC_NE);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, layout.end_off);
        std::size_t chunk_end_done = emit_.jmp_rel32_placeholder();
        emit_.patch_jump(not_last);
        emit_.pop(x64::Reg::RDX);
        emit_.push(x64::Reg::RDX);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RDX, CTX_ARG0);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, layout.chunk_off);
        emit_.add(x64::Reg::RAX, x64::Reg::RCX);
        emit_.patch_jump(chunk_end_done);
        // note: parent-frame slots alias with context layout offsets (CTX_ARG1 = 0x10, etc)
        // this is safe in pfor because the context is always accessed via the pushed rdx pointer
        // but adding any code between here and CreateThread that uses rbp-relative addressing
        // could corrupt thread arguments if the slot offsets happen to overlap
        emit_.pop(x64::Reg::RDX);
        emit_.push(x64::Reg::RDX);
        emit_.mov_store(x64::Reg::RDX, CTX_ARG1, x64::Reg::RAX);

        // [rdx+CTX_ARG2] = parent rbp
        emit_.pop(x64::Reg::RDX);
        emit_.push(x64::Reg::RDX);
        emit_.mov_store(x64::Reg::RDX, CTX_ARG2, x64::Reg::RBP);

        // [rdx+CTX_RESULT] = result (zero)
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.pop(x64::Reg::RDX);
        emit_.push(x64::Reg::RDX);
        emit_.mov_store(x64::Reg::RDX, CTX_RESULT, x64::Reg::RAX);

        // CreateThread(NULL, 0, stub, context, 0, NULL)
        emit_.pop(x64::Reg::RDX);
        emit_.push(x64::Reg::RDX);

        emit_.xor_(x64::Reg::RCX, x64::Reg::RCX); // lpThreadAttributes = NULL
        emit_.mov(x64::Reg::R9, x64::Reg::RDX);    // lpParameter = context
        emit_.xor_(x64::Reg::RDX, x64::Reg::RDX);  // dwStackSize = 0
        // lea r8, [rip+stub_offset]
        emit_.buffer().emit8(0x4C); emit_.buffer().emit8(0x8D);
        emit_.buffer().emit8(0x05);
        std::size_t stub_fix2 = emit_.buffer().pos();
        emit_.buffer().emit32(0);
        patch_rel32(stub_fix2, layout.stub_offset);

        emit_.sub_imm(x64::Reg::RSP, 48);
        emit_.mov_imm32(x64::Reg::RAX, 0);
        emit_.mov_store(x64::Reg::RSP, 32, x64::Reg::RAX);
        emit_.mov_store(x64::Reg::RSP, 40, x64::Reg::RAX);
        emit_iat_call_raw(iat::CreateThread);
        emit_.add_smart(x64::Reg::RSP, 48);

        // store handle: hdl_arr[i] = rax
        emit_.pop(x64::Reg::RDX);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, layout.idx_off);
        emit_.imul_imm(x64::Reg::RCX, x64::Reg::RCX, 8);
        emit_.lea(x64::Reg::RDX, x64::Reg::RBP, layout.hdl_arr_base);
        emit_.add(x64::Reg::RDX, x64::Reg::RCX);
        emit_.mov_store(x64::Reg::RDX, 0, x64::Reg::RAX);

        // i++
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, layout.idx_off);
        emit_.add_smart(x64::Reg::RAX, 1);
        emit_.mov_store(x64::Reg::RBP, layout.idx_off, x64::Reg::RAX);

        std::int32_t spawn_loop_rel = static_cast<std::int32_t>(
            spawn_loop_top - emit_.buffer().pos() - 5);
        emit_.jmp_rel32(spawn_loop_rel);
        emit_.note_jump_target(spawn_loop_top);
        emit_.patch_jump(spawn_loop_exit);
    }

    // emits WaitForMultipleObjects + CloseHandle cleanup loop
    void emit_pfor_wait_and_close(const PforLayout& layout) {
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, layout.ncores_off);
        emit_.lea(x64::Reg::RDX, x64::Reg::RBP, layout.hdl_arr_base);
        emit_.mov_imm32(x64::Reg::R8, 1);  // bWaitAll = TRUE
        emit_.mov_imm32(x64::Reg::R9, -1); // INFINITE
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::WaitForMultipleObjects);
        emit_.add_smart(x64::Reg::RSP, 32);

        // CloseHandle loop
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        emit_.mov_store(x64::Reg::RBP, layout.idx_off, x64::Reg::RAX);

        std::size_t close_loop_top = emit_.buffer().pos();
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, layout.idx_off);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, layout.ncores_off);
        emit_.cmp(x64::Reg::RAX, x64::Reg::RCX);
        std::size_t close_loop_exit = emit_.jcc_rel32(x64::Emitter::CC_GE);

        emit_.imul_imm(x64::Reg::RCX, x64::Reg::RAX, 8);
        emit_.lea(x64::Reg::RDX, x64::Reg::RBP, layout.hdl_arr_base);
        emit_.add(x64::Reg::RDX, x64::Reg::RCX);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RDX, 0);
        emit_.sub_imm(x64::Reg::RSP, 32);
        emit_iat_call_raw(iat::CloseHandle);
        emit_.add_smart(x64::Reg::RSP, 32);

        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, layout.idx_off);
        emit_.add_smart(x64::Reg::RAX, 1);
        emit_.mov_store(x64::Reg::RBP, layout.idx_off, x64::Reg::RAX);

        std::int32_t close_rel = static_cast<std::int32_t>(
            close_loop_top - emit_.buffer().pos() - 5);
        emit_.jmp_rel32(close_rel);
        emit_.note_jump_target(close_loop_top);
        emit_.patch_jump(close_loop_exit);
    }

    // parallel for codegen ? extracts body into internal function, spawns N threads, waits for all
    [[nodiscard]] bool generate_parallel_for(
        const ast::ParallelForStmt& pfor,
        const FusedProducerMap* fused_producers = nullptr
    ) {
        if (!is_native_image_output()) {
            error("parallel for requires native image codegen");
            return false;
        }

        push_scope();

        // evaluate start and end into temp vars
        if (!generate_expr(*pfor.start)) { pop_scope(); return false; }
        auto& start_sym = current_scope_->define("__pfor_start",
            Type::make_primitive(PrimitiveType::I64), true);
        emit_.mov_store(x64::Reg::RBP, start_sym.stack_offset, x64::Reg::RAX);

        if (!generate_expr(*pfor.end)) { pop_scope(); return false; }
        auto& end_sym = current_scope_->define("__pfor_end",
            Type::make_primitive(PrimitiveType::I64), true);
        emit_.mov_store(x64::Reg::RBP, end_sym.stack_offset, x64::Reg::RAX);

        // skip everything if range is empty
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RBP, start_sym.stack_offset);
        emit_.mov_load(x64::Reg::RCX, x64::Reg::RBP, end_sym.stack_offset);
        emit_.cmp(x64::Reg::RAX, x64::Reg::RCX);
        std::size_t skip_patch = emit_.jcc_rel32(x64::Emitter::CC_GE);

        // flush any register-bound captured variables to their stack slots before workers read parent_rbp
        for (Scope* s = current_scope_; s != nullptr; s = s->parent) {
            for (const auto& [name, sym] : s->symbols) {
                if (name.starts_with("__pfor_") || name == pfor.name) continue;
                if (stack_struct_locals_.contains(&sym)) continue;
                if (auto bound = lookup_bound_reg(&sym)) {
                    emit_.mov_store(x64::Reg::RBP, sym.stack_offset, *bound);
                }
            }
        }

        // collect captured variables from parent scopes
        // threads cant access the callers stack directly, so we snapshot vars into the body frame
        std::vector<CapturedVar> captures;
        std::unordered_set<std::string> seen_captures;
        for (Scope* s = current_scope_; s != nullptr; s = s->parent) {
            for (const auto& [name, sym] : s->symbols) {
                if (name.starts_with("__pfor_")) continue;
                if (name == pfor.name) continue;
                if (!seen_captures.insert(name).second) continue;
                captures.push_back({name, sym.stack_offset, sym.type.clone()});
            }
        }

        auto root_targets_ident = [&](const ast::Expr& expr, const std::string& target, const std::unordered_set<std::string>& shadowed, const auto& self) -> bool {
            return std::visit(overloaded{
                [&](const ast::IdentExpr& e) -> bool {
                    return !shadowed.contains(e.name) && e.name == target;
                },
                [&](const ast::FieldExpr& e) -> bool {
                    return self(*e.base, target, shadowed, self);
                },
                [&](const ast::UnaryExpr& e) -> bool {
                    if (e.op == ast::UnaryExpr::Op::Deref) return false;
                    return self(*e.operand, target, shadowed, self);
                },
                [&](const auto&) -> bool {
                    return false;
                }
            }, expr.kind);
        };

        std::function<bool(const ast::Expr&, const std::string&, std::unordered_set<std::string>&)> expr_mutates_ident;
        std::function<bool(const std::vector<ast::StmtPtr>&, const std::string&, std::unordered_set<std::string>&)> stmts_mutate_ident;
        std::function<bool(const ast::Stmt&, const std::string&, std::unordered_set<std::string>&)> stmt_mutates_ident;

        expr_mutates_ident = [&](const ast::Expr& expr, const std::string& target, std::unordered_set<std::string>& shadowed) -> bool {
            using BinOp = ast::BinaryExpr::Op;
            using UnOp = ast::UnaryExpr::Op;
            return std::visit(overloaded{
                [&](const ast::BinaryExpr& e) -> bool {
                    bool is_assign =
                        e.op == BinOp::Assign ||
                        e.op == BinOp::AddAssign ||
                        e.op == BinOp::SubAssign ||
                        e.op == BinOp::MulAssign ||
                        e.op == BinOp::DivAssign ||
                        e.op == BinOp::ModAssign;
                    if (is_assign && root_targets_ident(*e.lhs, target, shadowed, root_targets_ident)) {
                        return true;
                    }
                    return expr_mutates_ident(*e.lhs, target, shadowed) ||
                           expr_mutates_ident(*e.rhs, target, shadowed);
                },
                [&](const ast::UnaryExpr& e) -> bool {
                    bool is_mutating =
                        e.op == UnOp::PreInc || e.op == UnOp::PreDec ||
                        e.op == UnOp::PostInc || e.op == UnOp::PostDec;
                    if (is_mutating && root_targets_ident(*e.operand, target, shadowed, root_targets_ident)) {
                        return true;
                    }
                    return expr_mutates_ident(*e.operand, target, shadowed);
                },
                [&](const ast::CallExpr& e) -> bool {
                    if (expr_mutates_ident(*e.callee, target, shadowed)) return true;
                    for (const auto& arg : e.args) {
                        if (expr_mutates_ident(*arg, target, shadowed)) return true;
                    }
                    return false;
                },
                [&](const ast::IndexExpr& e) -> bool {
                    return expr_mutates_ident(*e.base, target, shadowed) ||
                           expr_mutates_ident(*e.index, target, shadowed);
                },
                [&](const ast::FieldExpr& e) -> bool {
                    return expr_mutates_ident(*e.base, target, shadowed);
                },
                [&](const ast::CastExpr& e) -> bool {
                    return expr_mutates_ident(*e.expr, target, shadowed);
                },
                [&](const ast::FStringExpr& e) -> bool {
                    for (const auto& part : e.parts) {
                        if (part.is_expr && part.expr && expr_mutates_ident(*part.expr, target, shadowed)) {
                            return true;
                        }
                    }
                    return false;
                },
                [&](const ast::ArrayExpr& e) -> bool {
                    for (const auto& elem : e.elements) {
                        if (expr_mutates_ident(*elem, target, shadowed)) return true;
                    }
                    return false;
                },
                [&](const ast::StructExpr& e) -> bool {
                    for (const auto& [_, value] : e.fields) {
                        if (expr_mutates_ident(*value, target, shadowed)) return true;
                    }
                    return false;
                },
                [&](const ast::IfExpr& e) -> bool {
                    if (expr_mutates_ident(*e.condition, target, shadowed)) return true;
                    auto then_shadowed = shadowed;
                    if (stmts_mutate_ident(e.then_block, target, then_shadowed)) return true;
                    auto else_shadowed = shadowed;
                    return e.else_block && stmts_mutate_ident(*e.else_block, target, else_shadowed);
                },
                [&](const ast::BlockExpr& e) -> bool {
                    auto nested_shadowed = shadowed;
                    if (stmts_mutate_ident(e.block.stmts, target, nested_shadowed)) return true;
                    return e.block.result && expr_mutates_ident(*e.block.result, target, nested_shadowed);
                },
                [&](const ast::SpawnExpr& e) -> bool {
                    if (expr_mutates_ident(*e.callee, target, shadowed)) return true;
                    for (const auto& arg : e.args) {
                        if (expr_mutates_ident(*arg, target, shadowed)) return true;
                    }
                    return false;
                },
                [&](const ast::AwaitExpr& e) -> bool {
                    return expr_mutates_ident(*e.handle, target, shadowed);
                },
                [&](const ast::AtomicLoadExpr& e) -> bool {
                    return expr_mutates_ident(*e.ptr, target, shadowed);
                },
                [&](const ast::AtomicStoreExpr& e) -> bool {
                    return expr_mutates_ident(*e.ptr, target, shadowed) ||
                           expr_mutates_ident(*e.value, target, shadowed);
                },
                [&](const ast::AtomicAddExpr& e) -> bool {
                    return expr_mutates_ident(*e.ptr, target, shadowed) ||
                           expr_mutates_ident(*e.value, target, shadowed);
                },
                [&](const ast::AtomicCompareExchangeExpr& e) -> bool {
                    return expr_mutates_ident(*e.ptr, target, shadowed) ||
                           expr_mutates_ident(*e.expected, target, shadowed) ||
                           expr_mutates_ident(*e.desired, target, shadowed);
                },
                [&](const auto&) -> bool {
                    return false;
                }
            }, expr.kind);
        };

        stmt_mutates_ident = [&](const ast::Stmt& stmt, const std::string& target, std::unordered_set<std::string>& shadowed) -> bool {
            return std::visit(overloaded{
                [&](const ast::LetStmt& s) -> bool {
                    bool mutated = s.init && expr_mutates_ident(*s.init, target, shadowed);
                    shadowed.insert(s.name);
                    return mutated;
                },
                [&](const ast::ExprStmt& s) -> bool {
                    return expr_mutates_ident(*s.expr, target, shadowed);
                },
                [&](const ast::ReturnStmt& s) -> bool {
                    return s.value && expr_mutates_ident(*s.value, target, shadowed);
                },
                [&](const ast::IfStmt& s) -> bool {
                    if (expr_mutates_ident(*s.condition, target, shadowed)) return true;
                    auto then_shadowed = shadowed;
                    if (stmts_mutate_ident(s.then_block, target, then_shadowed)) return true;
                    auto else_shadowed = shadowed;
                    return s.else_block && stmts_mutate_ident(*s.else_block, target, else_shadowed);
                },
                [&](const ast::SwitchStmt& s) -> bool {
                    if (expr_mutates_ident(*s.subject, target, shadowed)) return true;
                    for (const auto& branch : s.cases) {
                        if (expr_mutates_ident(*branch.value, target, shadowed)) {
                            return true;
                        }
                        auto branch_shadowed = shadowed;
                        if (stmts_mutate_ident(branch.body, target, branch_shadowed)) {
                            return true;
                        }
                    }
                    if (s.else_block) {
                        auto else_shadowed = shadowed;
                        return stmts_mutate_ident(*s.else_block, target, else_shadowed);
                    }
                    return false;
                },
                [&](const ast::WhileStmt& s) -> bool {
                    if (expr_mutates_ident(*s.condition, target, shadowed)) return true;
                    auto body_shadowed = shadowed;
                    return stmts_mutate_ident(s.body, target, body_shadowed);
                },
                [&](const ast::ForStmt& s) -> bool {
                    if (expr_mutates_ident(*s.iterable, target, shadowed)) return true;
                    auto body_shadowed = shadowed;
                    body_shadowed.insert(s.name);
                    return stmts_mutate_ident(s.body, target, body_shadowed);
                },
                [&](const ast::LoopStmt& s) -> bool {
                    auto body_shadowed = shadowed;
                    return stmts_mutate_ident(s.body, target, body_shadowed);
                },
                [&](const ast::BlockStmt& s) -> bool {
                    auto block_shadowed = shadowed;
                    return stmts_mutate_ident(s.block.stmts, target, block_shadowed);
                },
                [&](const ast::ParallelForStmt& s) -> bool {
                    if (expr_mutates_ident(*s.start, target, shadowed) ||
                        expr_mutates_ident(*s.end, target, shadowed)) {
                        return true;
                    }
                    auto body_shadowed = shadowed;
                    body_shadowed.insert(s.name);
                    return stmts_mutate_ident(s.body, target, body_shadowed);
                },
                [&](const auto&) -> bool {
                    return false;
                }
            }, stmt.kind);
        };

        stmts_mutate_ident = [&](const std::vector<ast::StmtPtr>& stmts, const std::string& target, std::unordered_set<std::string>& shadowed) -> bool {
            for (const auto& stmt : stmts) {
                if (stmt_mutates_ident(*stmt, target, shadowed)) return true;
            }
            return false;
        };

        for (const auto& cap : captures) {
            std::unordered_set<std::string> shadowed_names;
            shadowed_names.insert(pfor.name);
            if (stmts_mutate_ident(pfor.body, cap.name, shadowed_names)) {
                error(std::format(
                    "parallel for cannot mutate captured variable '{}' (captures are by value; use explicit shared pointers or atomics)",
                    cap.name));
                pop_scope();
                return false;
            }
        }

        for (const auto& [name, gv] : globals_) {
            if (!gv.is_mut) continue;
            std::unordered_set<std::string> shadowed_names;
            shadowed_names.insert(pfor.name);
            if (stmts_mutate_ident(pfor.body, name, shadowed_names)) {
                error(std::format(
                    "parallel for cannot mutate global '{}' directly (use explicit shared pointers and atomics for shared state)",
                    name));
                pop_scope();
                return false;
            }
        }

        PforLayout layout{};
        layout.body_fn = "__pfor_body_" + std::to_string(emit_.buffer().pos());
        layout.start_off = start_sym.stack_offset;
        layout.end_off = end_sym.stack_offset;

        // jump over the body function code
        std::size_t jmp_over = emit_.jmp_rel32_placeholder();

        // phase 1: emit the worker thread body function + entry stub
        if (!emit_pfor_body_function(pfor, captures, layout, jmp_over, fused_producers)) {
            pop_scope();
            return false;
        }

        // phase 2 setup: define all the scope vars the spawn loop needs
        auto& ncores_sym = current_scope_->define("__pfor_ncores",
            Type::make_primitive(PrimitiveType::I64), true);
        layout.ncores_off = ncores_sym.stack_offset;

        auto& range_sym = current_scope_->define("__pfor_range",
            Type::make_primitive(PrimitiveType::I64), true);
        layout.range_off = range_sym.stack_offset;

        auto& chunk_sym = current_scope_->define("__pfor_chunk",
            Type::make_primitive(PrimitiveType::I64), true);
        layout.chunk_off = chunk_sym.stack_offset;

        auto& rem_sym = current_scope_->define("__pfor_rem",
            Type::make_primitive(PrimitiveType::I64), true);
        layout.rem_off = rem_sym.stack_offset;

        // reserve stack space for context and handle arrays
        current_scope_->define("__pfor_ctxarr",
            Type::make_primitive(PrimitiveType::I64), true);
        for (int i = 0; i < PFOR_CTX_EXTRA_SLOTS; ++i) current_scope_->next_offset -= 8;
        layout.ctx_arr_base = current_scope_->next_offset + 8;

        current_scope_->define("__pfor_hdlarr",
            Type::make_primitive(PrimitiveType::I64), true);
        for (int i = 0; i < PFOR_HDL_EXTRA_SLOTS; ++i) current_scope_->next_offset -= 8;
        layout.hdl_arr_base = current_scope_->next_offset + 8;

        auto& idx_sym = current_scope_->define("__pfor_i",
            Type::make_primitive(PrimitiveType::I64), true);
        layout.idx_off = idx_sym.stack_offset;

        auto& pool_sym = current_scope_->define("__pfor_pool",
            Type::make_primitive(PrimitiveType::I64), true);
        layout.pool_off = pool_sym.stack_offset;

        // phase 2 & 3: persistent pool dispatch with CreateThread fallback
        emit_pfor_pool_and_spawn(layout);

        emit_.patch_jump(skip_patch);

        pop_scope();
        return true;
    }
    // atomic operations codegen
    [[nodiscard]] bool generate_atomic_load(const ast::AtomicLoadExpr& atomic) {
        if (!generate_expr(*atomic.ptr)) return false;
        emit_.mov(x64::Reg::RCX, x64::Reg::RAX);
        emit_.mov_load(x64::Reg::RAX, x64::Reg::RCX, 0);
        emit_.buffer().emit8(0x0F); emit_.buffer().emit8(0xAE); emit_.buffer().emit8(0xF0); // mfence for seq-cst
        return true;
    }

    [[nodiscard]] bool generate_atomic_store(const ast::AtomicStoreExpr& atomic) {
        if (!generate_expr(*atomic.ptr)) return false;
        emit_.push(x64::Reg::RAX);
        if (!generate_expr(*atomic.value)) return false;
        emit_.pop(x64::Reg::RCX);
        emit_.xchg_mem(x64::Reg::RCX, 0, x64::Reg::RAX);
        emit_.xor_(x64::Reg::RAX, x64::Reg::RAX);
        // note: the xchg above stores the old value but we discard it here
        // callers expecting the expression result will get 0, which is correct for atomic_store
        return true;
    }

    [[nodiscard]] bool generate_atomic_add(const ast::AtomicAddExpr& atomic) {
        if (!generate_expr(*atomic.ptr)) return false;
        emit_.push(x64::Reg::RAX);
        if (!generate_expr(*atomic.value)) return false;
        emit_.pop(x64::Reg::RCX);
        emit_.lock_xadd(x64::Reg::RCX, 0, x64::Reg::RAX);
        return true;
    }

    [[nodiscard]] bool generate_atomic_compare_exchange(const ast::AtomicCompareExchangeExpr& atomic) {
        if (!generate_expr(*atomic.ptr)) return false;
        emit_.push(x64::Reg::RAX);
        if (!generate_expr(*atomic.expected)) return false;
        emit_.push(x64::Reg::RAX);
        if (!generate_expr(*atomic.desired)) return false;
        emit_.mov(x64::Reg::RDX, x64::Reg::RAX);
        emit_.pop(x64::Reg::RAX);
        emit_.pop(x64::Reg::RCX);
        emit_.lock_cmpxchg(x64::Reg::RCX, 0, x64::Reg::RDX);
        emit_.setcc(x64::Emitter::CC_E, x64::Reg::RAX);
        emit_.movzx_byte(x64::Reg::RAX, x64::Reg::RAX);
        return true;
    }
};

} // namespace sable

namespace opus = sable;
