// sable public api module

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
#include <cstdio>
#include <cerrno>

// platform headers must go in global module fragment
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <stdlib.h>
#include <unistd.h>
#endif

export module sable;

export import sable.types;
export import sable.lexer;
export import sable.parser;
export import sable.ast;
export import sable.codegen;
export import sable.x64;
#if SABLE_BACKEND_WINDOWS
export import sable.pe;
#endif
#if SABLE_BACKEND_LINUX
export import sable.elf;
#endif
#if SABLE_BACKEND_UEFI
export import sable.uefi;
#endif
export import sable.errors;
export import sable.warnings;

import std;

export namespace sable {

// runtime builtins

// string table is shared by compiler-side runtime helpers
inline std::mutex& get_string_table_mutex() {
    static std::mutex mutex;
    return mutex;
}

inline std::vector<std::string>& get_string_table() {
    static std::vector<std::string> table;
    return table;
}

inline void reset_runtime_state() {
    std::lock_guard lock(get_string_table_mutex());
    get_string_table().clear();
}

extern "C" void sable_print_int(std::int64_t value) {
    std::println("{}", value);
}

extern "C" void sable_print_str(const char* str) {
    std::print("{}", str);
}

extern "C" void sable_print_newline() {
    std::println("");
}

extern "C" std::int64_t sable_read_file(std::int64_t filename_handle) {
    std::string path;
    {
        std::lock_guard lock(get_string_table_mutex());
        auto& table = get_string_table();
        if (filename_handle < 0 || filename_handle >= static_cast<std::int64_t>(table.size())) {
            return -1;
        }
        path = table[filename_handle];
    }
    
    std::ifstream file(path);
    if (!file) {
        return -1;
    }
    std::stringstream buffer;
    buffer << file.rdbuf();

    std::lock_guard lock(get_string_table_mutex());
    auto& table = get_string_table();
    std::int64_t handle = static_cast<std::int64_t>(table.size());
    table.push_back(buffer.str());
    return handle;
}

extern "C" std::int64_t sable_make_string(const char* str) {
    if (!str) return -1;
    std::lock_guard lock(get_string_table_mutex());
    auto& table = get_string_table();
    std::int64_t handle = static_cast<std::int64_t>(table.size());
    table.push_back(str);
    return handle;
}

extern "C" std::int64_t sable_string_length(std::int64_t handle) {
    std::lock_guard lock(get_string_table_mutex());
    auto& table = get_string_table();
    if (handle < 0 || handle >= static_cast<std::int64_t>(table.size())) {
        return 0;
    }
    return static_cast<std::int64_t>(table[handle].size());
}

extern "C" std::int64_t sable_string_get_char(std::int64_t handle, std::int64_t index) {
    std::lock_guard lock(get_string_table_mutex());
    auto& table = get_string_table();
    if (handle < 0 || handle >= static_cast<std::int64_t>(table.size())) {
        return 0;
    }
    const auto& str = table[handle];
    if (index < 0 || index >= static_cast<std::int64_t>(str.size())) {
        return 0;
    }
    return static_cast<std::int64_t>(static_cast<unsigned char>(str[index]));
}

extern "C" void sable_print_string(std::int64_t handle) {
    std::string value;
    {
        std::lock_guard lock(get_string_table_mutex());
        auto& table = get_string_table();
        if (handle < 0 || handle >= static_cast<std::int64_t>(table.size())) {
            return;
        }
        value = table[handle];
    }
    std::print("{}", value);
}

extern "C" std::int64_t sable_write_file(std::int64_t filename_handle, std::int64_t content_handle) {
    std::string path;
    std::string content;
    {
        std::lock_guard lock(get_string_table_mutex());
        auto& table = get_string_table();
        if (filename_handle < 0 || filename_handle >= static_cast<std::int64_t>(table.size())) {
            return -1;
        }
        if (content_handle < 0 || content_handle >= static_cast<std::int64_t>(table.size())) {
            return -1;
        }
        path = table[filename_handle];
        content = table[content_handle];
    }
    
    std::ofstream file(path, std::ios::binary);
    if (!file) {
        return -1;
    }
    file.write(content.data(), content.size());
    return static_cast<std::int64_t>(content.size());
}

extern "C" std::int64_t sable_malloc(std::int64_t size) {
    if (size <= 0) return 0;
    void* ptr = std::malloc(static_cast<std::size_t>(size));
    return reinterpret_cast<std::int64_t>(ptr);
}

extern "C" void sable_free(std::int64_t ptr) {
    std::free(reinterpret_cast<void*>(ptr));
}

// raw memory access for systems programming

extern "C" std::int64_t sable_mem_read_i8(std::int64_t addr) {
    if (addr == 0) return 0;
    return static_cast<std::int64_t>(*reinterpret_cast<std::int8_t*>(addr));
}

extern "C" std::int64_t sable_mem_read_i16(std::int64_t addr) {
    if (addr == 0) return 0;
    return static_cast<std::int64_t>(*reinterpret_cast<std::int16_t*>(addr));
}

extern "C" std::int64_t sable_mem_read_i32(std::int64_t addr) {
    if (addr == 0) return 0;
    return static_cast<std::int64_t>(*reinterpret_cast<std::int32_t*>(addr));
}

extern "C" std::int64_t sable_mem_read_i64(std::int64_t addr) {
    if (addr == 0) return 0;
    return *reinterpret_cast<std::int64_t*>(addr);
}

extern "C" double sable_mem_read_f32(std::int64_t addr) {
    if (addr == 0) return 0.0;
    return static_cast<double>(*reinterpret_cast<float*>(addr));
}

extern "C" double sable_mem_read_f64(std::int64_t addr) {
    if (addr == 0) return 0.0;
    return *reinterpret_cast<double*>(addr);
}

// same as i64 but semantically a pointer
extern "C" std::int64_t sable_mem_read_ptr(std::int64_t addr) {
    if (addr == 0) return 0;
    return *reinterpret_cast<std::int64_t*>(addr);
}

extern "C" void sable_mem_write_i8(std::int64_t addr, std::int64_t value) {
    if (addr == 0) return;
    *reinterpret_cast<std::int8_t*>(addr) = static_cast<std::int8_t>(value);
}

extern "C" void sable_mem_write_i16(std::int64_t addr, std::int64_t value) {
    if (addr == 0) return;
    *reinterpret_cast<std::int16_t*>(addr) = static_cast<std::int16_t>(value);
}

extern "C" void sable_mem_write_i32(std::int64_t addr, std::int64_t value) {
    if (addr == 0) return;
    *reinterpret_cast<std::int32_t*>(addr) = static_cast<std::int32_t>(value);
}

extern "C" void sable_mem_write_i64(std::int64_t addr, std::int64_t value) {
    if (addr == 0) return;
    *reinterpret_cast<std::int64_t*>(addr) = value;
}

extern "C" void sable_mem_write_f32(std::int64_t addr, double value) {
    if (addr == 0) return;
    *reinterpret_cast<float*>(addr) = static_cast<float>(value);
}

extern "C" void sable_mem_write_f64(std::int64_t addr, double value) {
    if (addr == 0) return;
    *reinterpret_cast<double*>(addr) = value;
}

extern "C" void sable_mem_write_ptr(std::int64_t addr, std::int64_t value) {
    if (addr == 0) return;
    *reinterpret_cast<std::int64_t*>(addr) = value;
}

extern "C" void sable_mem_copy(std::int64_t dest, std::int64_t src, std::int64_t size) {
    if (dest == 0 || src == 0 || size <= 0) return;
    std::memcpy(reinterpret_cast<void*>(dest), reinterpret_cast<void*>(src), static_cast<std::size_t>(size));
}

extern "C" void sable_mem_set(std::int64_t dest, std::int64_t value, std::int64_t size) {
    if (dest == 0 || size <= 0) return;
    std::memset(reinterpret_cast<void*>(dest), static_cast<int>(value), static_cast<std::size_t>(size));
}

// ffi - windows api

#ifdef _WIN32

extern "C" std::int64_t sable_get_module(std::int64_t name_handle) {
    std::string name;
    {
        std::lock_guard lock(get_string_table_mutex());
        auto& table = get_string_table();
        if (name_handle < 0 || name_handle >= static_cast<std::int64_t>(table.size())) {
            return reinterpret_cast<std::int64_t>(GetModuleHandleA(nullptr));
        }
        name = table[name_handle];
    }
    HMODULE mod = GetModuleHandleA(name.c_str());
    return reinterpret_cast<std::int64_t>(mod);
}

extern "C" std::int64_t sable_get_module_str(const char* name) {
    HMODULE mod = GetModuleHandleA(name);
    return reinterpret_cast<std::int64_t>(mod);
}

extern "C" std::int64_t sable_load_library(std::int64_t name_handle) {
    std::string name;
    {
        std::lock_guard lock(get_string_table_mutex());
        auto& table = get_string_table();
        if (name_handle < 0 || name_handle >= static_cast<std::int64_t>(table.size())) {
            return 0;
        }
        name = table[name_handle];
    }
    HMODULE mod = LoadLibraryA(name.c_str());
    return reinterpret_cast<std::int64_t>(mod);
}

extern "C" std::int64_t sable_get_proc(std::int64_t module, std::int64_t name_handle) {
    std::string name;
    {
        std::lock_guard lock(get_string_table_mutex());
        auto& table = get_string_table();
        if (name_handle < 0 || name_handle >= static_cast<std::int64_t>(table.size())) {
            return 0;
        }
        name = table[name_handle];
    }
    FARPROC proc = GetProcAddress(
        reinterpret_cast<HMODULE>(module),
        name.c_str()
    );
    return reinterpret_cast<std::int64_t>(proc);
}

extern "C" std::int64_t sable_get_last_error() {
    return static_cast<std::int64_t>(GetLastError());
}

// need a console for dll debugging since dlls dont have one
extern "C" std::int64_t sable_alloc_console() {
    if (AllocConsole()) {
        FILE* fp = nullptr;
        if (freopen_s(&fp, "CONOUT$", "w", stdout) != 0) return 0;
        if (freopen_s(&fp, "CONOUT$", "w", stderr) != 0) return 0;
        if (freopen_s(&fp, "CONIN$", "r", stdin) != 0) return 0;
        SetConsoleTitleA("Sable Console");
        
        return 1;
    }
    return 0;
}

extern "C" void sable_free_console() {
    FreeConsole();
}

extern "C" void sable_set_console_title(std::int64_t title_handle) {
    std::string title;
    {
        std::lock_guard lock(get_string_table_mutex());
        auto& table = get_string_table();
        if (title_handle < 0 || title_handle >= static_cast<std::int64_t>(table.size())) {
            return;
        }
        title = table[title_handle];
    }
    SetConsoleTitleA(title.c_str());
}

extern "C" std::int64_t sable_virtual_protect(std::int64_t address, std::int64_t size, std::int64_t new_protect) {
    DWORD old_protect;
    BOOL result = VirtualProtect(
        reinterpret_cast<void*>(address),
        static_cast<SIZE_T>(size),
        static_cast<DWORD>(new_protect),
        &old_protect
    );
    if (result) {
        return static_cast<std::int64_t>(old_protect);
    }
    return -1;
}

extern "C" std::int64_t sable_read_process_memory(std::int64_t process, std::int64_t address, std::int64_t buffer, std::int64_t size) {
    SIZE_T bytes_read;
    BOOL result = ReadProcessMemory(
        reinterpret_cast<HANDLE>(process),
        reinterpret_cast<void*>(address),
        reinterpret_cast<void*>(buffer),
        static_cast<SIZE_T>(size),
        &bytes_read
    );
    return result ? static_cast<std::int64_t>(bytes_read) : -1;
}

extern "C" std::int64_t sable_write_process_memory(std::int64_t process, std::int64_t address, std::int64_t buffer, std::int64_t size) {
    SIZE_T bytes_written;
    BOOL result = WriteProcessMemory(
        reinterpret_cast<HANDLE>(process),
        reinterpret_cast<void*>(address),
        reinterpret_cast<void*>(buffer),
        static_cast<SIZE_T>(size),
        &bytes_written
    );
    return result ? static_cast<std::int64_t>(bytes_written) : -1;
}

extern "C" std::int64_t sable_get_current_process() {
    return reinterpret_cast<std::int64_t>(GetCurrentProcess());
}

extern "C" std::int64_t sable_get_current_process_id() {
    return static_cast<std::int64_t>(GetCurrentProcessId());
}

#else
// non-windows stubs
extern "C" std::int64_t sable_get_module(std::int64_t name_handle) { return 0; }
extern "C" std::int64_t sable_get_module_str(const char* name) { return 0; }
extern "C" std::int64_t sable_load_library(std::int64_t name_handle) { return 0; }
extern "C" std::int64_t sable_get_proc(std::int64_t module, std::int64_t name_handle) { return 0; }
extern "C" std::int64_t sable_get_last_error() { return 0; }
extern "C" std::int64_t sable_alloc_console() { return 0; }
extern "C" void sable_free_console() {}
extern "C" void sable_set_console_title(std::int64_t) {}
extern "C" std::int64_t sable_virtual_protect(std::int64_t address, std::int64_t size, std::int64_t new_protect) { return -1; }
extern "C" std::int64_t sable_read_process_memory(std::int64_t process, std::int64_t address, std::int64_t buffer, std::int64_t size) { return -1; }
extern "C" std::int64_t sable_write_process_memory(std::int64_t process, std::int64_t address, std::int64_t buffer, std::int64_t size) { return -1; }
extern "C" std::int64_t sable_get_current_process() { return 0; }
extern "C" std::int64_t sable_get_current_process_id() { return 0; }
#endif

// layout: arr[0] = length, arr[1..n] = elements
extern "C" std::int64_t sable_array_new(std::int64_t size) {
    if (size < 0) return 0;
    std::int64_t* arr = static_cast<std::int64_t*>(std::malloc((size + 1) * sizeof(std::int64_t)));
    if (!arr) return 0;
    arr[0] = size;
    for (std::int64_t i = 1; i <= size; ++i) {
        arr[i] = 0;
    }
    return reinterpret_cast<std::int64_t>(arr);
}

extern "C" std::int64_t sable_array_get(std::int64_t arr_ptr, std::int64_t index) {
    std::int64_t* arr = reinterpret_cast<std::int64_t*>(arr_ptr);
    if (!arr || index < 0 || index >= arr[0]) return 0;
    return arr[index + 1];
}

extern "C" void sable_array_set(std::int64_t arr_ptr, std::int64_t index, std::int64_t value) {
    std::int64_t* arr = reinterpret_cast<std::int64_t*>(arr_ptr);
    if (!arr || index < 0 || index >= arr[0]) return;
    arr[index + 1] = value;
}

extern "C" std::int64_t sable_array_len(std::int64_t arr_ptr) {
    std::int64_t* arr = reinterpret_cast<std::int64_t*>(arr_ptr);
    if (!arr) return 0;
    return arr[0];
}

extern "C" void sable_array_free(std::int64_t arr_ptr) {
    std::free(reinterpret_cast<void*>(arr_ptr));
}

extern "C" std::int64_t sable_string_append(std::int64_t handle1, std::int64_t handle2) {
    std::lock_guard lock(get_string_table_mutex());
    auto& table = get_string_table();
    if (handle1 < 0 || handle1 >= static_cast<std::int64_t>(table.size())) return -1;
    if (handle2 < 0 || handle2 >= static_cast<std::int64_t>(table.size())) return -1;
    
    std::int64_t new_handle = static_cast<std::int64_t>(table.size());
    // build the string before push_back to avoid iterator invalidation
    auto new_str = table[handle1] + table[handle2];
    table.push_back(std::move(new_str));
    return new_handle;
}

extern "C" std::int64_t sable_int_to_string(std::int64_t value) {
    std::lock_guard lock(get_string_table_mutex());
    auto& table = get_string_table();
    std::int64_t handle = static_cast<std::int64_t>(table.size());
    table.push_back(std::to_string(value));
    return handle;
}

extern "C" void sable_print_char(std::int64_t ch) {
    std::print("{}", static_cast<char>(ch));
}

// self-hosting helpers

// byte buffer ops for x64 codegen
// layout: arr[-1] = capacity, arr[0] = length, arr[1..n] = data
// this is compatible with the regular array layout from arr[0] onward,
// so array_get/array_set/array_len/write_bytes all still work
// runtime functions used by compiler-side lowering
struct RuntimeFunctions {
    // core i/o
    RtVoidI64   print_int = &sable_print_int;
    RtVoidStr   print_str = &sable_print_str;
    RtVoid      print_newline = &sable_print_newline;
    RtI64I64    read_file = &sable_read_file;
    RtI64I64    string_length = &sable_string_length;
    RtI64I64I64 string_get_char = &sable_string_get_char;
    RtVoidI64   print_string = &sable_print_string;
    RtI64Str    make_string = &sable_make_string;
    RtI64I64I64 write_file = &sable_write_file;

    // memory
    RtI64I64    malloc_fn = &sable_malloc;
    RtVoidI64   free_fn = &sable_free;

    // arrays
    RtI64I64    array_new = &sable_array_new;
    RtI64I64I64 array_get = &sable_array_get;
    RtVoidI64I64I64 array_set = &sable_array_set;
    RtI64I64    array_len = &sable_array_len;
    RtVoidI64   array_free = &sable_array_free;

    // strings
    RtI64I64I64 string_append = &sable_string_append;
    RtI64I64    int_to_string = &sable_int_to_string;
    RtVoidI64   print_char = &sable_print_char;

    // ffi
    RtI64I64    get_module = &sable_get_module;
    RtI64I64    load_library = &sable_load_library;
    RtI64I64I64 get_proc = &sable_get_proc;
    std::int64_t(*get_last_error)() = &sable_get_last_error;
    RtI64I64I64I64 virtual_protect = &sable_virtual_protect;
    std::int64_t(*get_current_process)() = &sable_get_current_process;
    std::int64_t(*get_current_process_id)() = &sable_get_current_process_id;
};

// meyers singleton so this works across module boundaries
inline RuntimeFunctions& get_runtime() {
    static RuntimeFunctions instance;
    return instance;
}

// compiler

struct CompileOptions {
    std::string_view source;
    std::string_view filename = "<input>";
    std::string project_root;
    std::vector<std::string> import_search_paths;
    OutputKind output_kind = OutputKind::Raw;
    ast::HealingMode healing_mode = ast::HealingMode::Off;
    bool debug_info = false;
    bool collect_line_map = false;
    bool collect_function_artifacts = false;
    bool collect_timings = false;
    bool collect_function_offsets = true;
    bool vectorize = true;
    warnings::WarningPolicy warning_policy{};
};

struct TimingEntry {
    std::string name;
    double ms = 0.0;
};

struct FunctionArtifact {
    std::string name;
    std::string source_file;
    std::uint32_t source_line_start = 0;
    std::uint32_t source_line_end = 0;
    std::size_t code_offset = 0;
    std::size_t code_size = 0;
    bool is_extern = false;
};

class Compiler {
public:
    struct Result {
        bool success = false;
        std::vector<std::string> errors;
        std::vector<std::string> warnings;
        std::vector<TimingEntry> timings;
        std::vector<std::uint8_t> code;
        std::unordered_map<std::string, std::size_t> function_offsets;
        std::vector<FunctionArtifact> functions;
        
        // iat fixups for pe generation
        std::vector<IatFixup> iat_fixups;
        
        // instruction offset -> source line mapping
        std::vector<LineMapEntry> line_map;
        
        // set when code has a writable slot in .text for globals base ptr
        bool needs_writable_text = false;
        std::optional<std::size_t> main_offset;
    };

    Compiler() = default;

    static RuntimeFunctions& runtime() { return get_runtime(); }

    static void append_timing(std::vector<TimingEntry>& timings, std::string_view name, double ms) {
        timings.push_back(TimingEntry{
            .name = std::string(name),
            .ms = ms
        });
    }

    Result compile(const CompileOptions& opts) {
        auto now = [] { return std::chrono::steady_clock::now(); };
        auto elapsed_ms = [](auto start, auto end) {
            return std::chrono::duration<double, std::milli>(end - start).count();
        };

        auto compile_start = now();
        auto source = opts.source;
        auto filename = opts.filename;
        auto project_root = opts.project_root;
        auto import_search_paths = opts.import_search_paths;
        auto output_kind = opts.output_kind;
        auto healing_mode = opts.healing_mode;
        [[maybe_unused]] auto debug_info = opts.debug_info;
        Result result;

        auto lex_start = now();
        Lexer lexer(source, filename);
        auto tokens = lexer.tokenize_all();
        if (opts.collect_timings) {
            append_timing(result.timings, "lexer.tokenize", elapsed_ms(lex_start, now()));
        }

        for (const auto& tok : tokens) {
            if (tok.kind == TokenKind::Error) {
                result.errors.push_back(std::format("{}:{}:{}: lexer error: {}", 
                    tok.loc.file, tok.loc.line, tok.loc.column, tok.text));
            }
        }
        if (!result.errors.empty()) {
            return result;
        }

        auto parse_start = now();
        Parser parser(std::move(tokens));
        auto mod_result = parser.parse_module(filename);
        if (opts.collect_timings) {
            append_timing(result.timings, "parser.parse_module", elapsed_ms(parse_start, now()));
        }
        
        if (!mod_result) {
            for (const auto& err : mod_result.error()) {
                result.errors.push_back(err.to_string());
            }
            return result;
        }

        ast::Module& mod = *mod_result;

        // static warning analysis (runs even when all warnings are off; the
        // policy decides what gets reported)
        auto warn_start = now();
        warnings::Analyzer analyzer(opts.warning_policy);
        auto warn_result = analyzer.analyze(mod);
        for (auto& w : warn_result.warnings) {
            result.warnings.push_back(std::move(w));
        }
        for (auto& e : warn_result.errors) {
            result.errors.push_back(std::move(e));
        }
        if (opts.collect_timings) {
            append_timing(result.timings, "warnings.analyze", elapsed_ms(warn_start, now()));
        }
        if (!result.errors.empty()) {
            return result;
        }

        auto codegen_setup_start = now();
        CodeGenerator codegen;
        auto& rt = get_runtime();
        codegen.set_runtime_pointers(RuntimePointers{
            .print_int = rt.print_int,
            .print_str = rt.print_str,
            .print_newline = rt.print_newline,
            .read_file = rt.read_file,
            .string_length = rt.string_length,
            .string_get_char = rt.string_get_char,
            .print_string = rt.print_string,
            .make_string = rt.make_string,
            .write_file = rt.write_file,
            .malloc_fn = rt.malloc_fn,
            .free_fn = rt.free_fn,
            .array_new = rt.array_new,
            .array_get = rt.array_get,
            .array_set = rt.array_set,
            .array_len = rt.array_len,
            .array_free = rt.array_free,
            .string_append = rt.string_append,
            .int_to_string = rt.int_to_string,
            .print_char = rt.print_char,
            .get_module = rt.get_module,
            .load_library = rt.load_library,
            .get_proc = rt.get_proc,
            .get_last_error = rt.get_last_error,
            .virtual_protect = rt.virtual_protect,
            .get_current_process = rt.get_current_process,
            .get_current_process_id = rt.get_current_process_id,
        });
        
        codegen.set_output_kind(output_kind);
        codegen.set_collect_line_map(opts.collect_line_map || opts.debug_info);
        codegen.set_collect_timings(opts.collect_timings);
        codegen.set_vectorize(opts.vectorize);
        
        codegen.set_source_path(std::string(filename));
        codegen.set_project_root(project_root);
        codegen.set_import_search_paths(import_search_paths);
        
        if (!output_backend_enabled(output_kind)) {
            result.errors.push_back(std::format(
                "target backend '{}' is disabled in this compiler build",
                output_kind_name(output_kind)));
            return result;
        }

        // native image layout needs startup code size so codegen offsets are correct
        if (output_is_native_image(output_kind)) {
            bool debug_mode = healing_mode != ast::HealingMode::Off;
            std::size_t startup_code_size = 0;
            if (output_is_pe(output_kind)) {
#if SABLE_BACKEND_WINDOWS
                startup_code_size = pe::PeImageGenerator::compute_layout(debug_mode, output_kind).startup_code_size;
#endif
            } else if (output_is_elf(output_kind)) {
#if SABLE_BACKEND_LINUX
                startup_code_size = elf::ElfImageGenerator::compute_layout(debug_mode).startup_code_size;
#endif
            } else if (output_is_uefi(output_kind)) {
#if SABLE_BACKEND_UEFI
                startup_code_size = uefi::UefiImageGenerator::compute_layout(debug_mode).startup_code_size;
#endif
            } else if (output_is_bios(output_kind)) {
#if SABLE_BACKEND_UEFI
                startup_code_size = uefi::BiosImageGenerator::compute_layout(debug_mode).startup_code_size;
#endif
            }
            codegen.set_user_code_offset(startup_code_size);
        }
        if (opts.collect_timings) {
            append_timing(result.timings, "compiler.setup_codegen", elapsed_ms(codegen_setup_start, now()));
        }
        
        auto codegen_start = now();
        if (!codegen.generate(mod)) {
            for (const auto& err : codegen.errors()) {
                result.errors.push_back(err);
            }
            return result;
        }
        if (opts.collect_timings) {
            append_timing(result.timings, "codegen.generate", elapsed_ms(codegen_start, now()));
            for (const auto& timing : codegen.timings()) {
                append_timing(result.timings, timing.first, timing.second);
            }
        }

        for (const auto& warning : codegen.warnings()) {
            result.warnings.push_back(warning);
        }

        auto copy_code_start = now();
        const auto& buf = codegen.emitter().buffer();
        result.code.assign(buf.data(), buf.data() + buf.pos());
        if (opts.collect_timings) {
            append_timing(result.timings, "compiler.copy_code", elapsed_ms(copy_code_start, now()));
        }

        auto collect_functions_start = now();
        for (const auto& [name, info] : codegen.functions()) {
            if (name == "main") {
                result.main_offset = info.code_offset;
            }
            if (opts.collect_function_offsets) {
                result.function_offsets[name] = info.code_offset;
            }
            if (opts.collect_function_artifacts) {
                result.functions.push_back(FunctionArtifact{
                    .name = name,
                    .source_file = info.source_file,
                    .source_line_start = info.source_line_start,
                    .source_line_end = info.source_line_end,
                    .code_offset = info.code_offset,
                    .code_size = info.code_size,
                    .is_extern = info.is_extern,
                });
            }
        }
        if (opts.collect_timings) {
            append_timing(result.timings, "compiler.collect_functions", elapsed_ms(collect_functions_start, now()));
        }

        if (opts.collect_line_map || opts.debug_info) {
            auto line_map_start = now();
            result.line_map = codegen.get_line_map();
            if (opts.collect_timings) {
                append_timing(result.timings, "compiler.collect_line_map", elapsed_ms(line_map_start, now()));
            }
        }

        if (output_is_native_image(output_kind)) {
            auto native_meta_start = now();
            result.iat_fixups = codegen.get_iat_fixups();
            result.needs_writable_text = codegen.has_global_slot();
            if (opts.collect_timings) {
                append_timing(result.timings, "compiler.collect_native_metadata", elapsed_ms(native_meta_start, now()));
            }
        }

        result.success = true;
        if (opts.collect_timings) {
            append_timing(result.timings, "compiler.total", elapsed_ms(compile_start, now()));
            std::println("\n\033[1;96mcompile timings:\033[0m");
            for (const auto& timing : result.timings) {
                std::println("  {:<30} {:>8.3f} ms", timing.name, timing.ms);
            }
        }
        return result;
    }

    std::expected<std::int64_t, std::string> compile_and_run(const CompileOptions& opts) {
        reset_runtime_state();
        auto run_opts = opts;
#ifdef _WIN32
        run_opts.output_kind = OutputKind::Exe;
#else
        run_opts.output_kind = OutputKind::Elf;
#endif
        auto result = compile(run_opts);
        
        if (!result.success) {
            std::string errors;
            for (const auto& e : result.errors) {
                errors += e + "\n";
            }
            if (errors.empty()) {
                errors = "compilation failed without a diagnostic";
            }
            return std::unexpected(errors);
        }

        if (!result.main_offset) {
            return std::unexpected("no main function found");
        }

        for (const auto& warning : result.warnings) {
            std::print(std::cerr, "\033[1;93mwarning:\033[0m {}\n", warning);
        }

        #if defined(_WIN32) && SABLE_BACKEND_WINDOWS
        pe::PeImageGenerator exe_gen;
        auto exe_bytes = exe_gen.generate({
            .code = result.code,
            .main_offset = result.main_offset.value(),
            .alloc_console = false,
            .iat_fixups = result.iat_fixups,
            .debug_source = opts.debug_info ? std::string(opts.source) : std::string{},
            .line_map = opts.debug_info ? result.line_map : std::vector<LineMapEntry>{},
            .healing_mode = opts.healing_mode,
            .output_kind = OutputKind::Exe,
            .writable_text = result.needs_writable_text,
        });

        auto temp_dir = std::filesystem::temp_directory_path();
        char temp_name[MAX_PATH]{};
        if (GetTempFileNameA(temp_dir.string().c_str(), "opu", 0, temp_name) == 0) {
            return std::unexpected("failed to create temp file for --run");
        }

        auto temp_path = std::filesystem::path(temp_name);
        auto exe_path = temp_path;
        exe_path.replace_extension(".exe");

        std::error_code ec;
        std::filesystem::remove(temp_path, ec);
        std::filesystem::remove(exe_path, ec);

        {
            std::ofstream out(exe_path, std::ios::binary);
            if (!out) {
                return std::unexpected(std::format("cannot write temp executable: {}", exe_path.string()));
            }
            out.write(reinterpret_cast<const char*>(exe_bytes.data()), static_cast<std::streamsize>(exe_bytes.size()));
            out.close();
            if (!out) {
                return std::unexpected(std::format("failed writing temp executable: {}", exe_path.string()));
            }
        }

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        HANDLE child_out_read = nullptr;
        HANDLE child_out_write = nullptr;
        if (!CreatePipe(&child_out_read, &child_out_write, &sa, 0)) {
            std::filesystem::remove(exe_path, ec);
            return std::unexpected("failed to create output pipe for --run");
        }
        SetHandleInformation(child_out_read, HANDLE_FLAG_INHERIT, 0);

        std::string command_line = std::format("\"{}\"", exe_path.string());
        STARTUPINFOA si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = child_out_write;
        si.hStdError = child_out_write;

        PROCESS_INFORMATION pi{};
        BOOL launched = CreateProcessA(
            exe_path.string().c_str(),
            command_line.data(),
            nullptr,
            nullptr,
            TRUE,
            0,
            nullptr,
            nullptr,
            &si,
            &pi
        );

        if (!launched) {
            auto err = GetLastError();
            CloseHandle(child_out_read);
            CloseHandle(child_out_write);
            std::filesystem::remove(exe_path, ec);
            return std::unexpected(std::format(
                "failed to launch temp executable (error {})",
                static_cast<unsigned long>(err)
            ));
        }

        CloseHandle(child_out_write);

        std::thread output_pump([child_out_read]() {
            char buffer[4096];
            DWORD bytes_read = 0;
            while (ReadFile(child_out_read, buffer, sizeof(buffer), &bytes_read, nullptr) && bytes_read > 0) {
                std::cout.write(buffer, static_cast<std::streamsize>(bytes_read));
                std::cout.flush();
            }
            CloseHandle(child_out_read);
        });

        WaitForSingleObject(pi.hProcess, INFINITE);

        DWORD exit_code = 0;
        if (!GetExitCodeProcess(pi.hProcess, &exit_code)) {
            auto err = GetLastError();
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            output_pump.join();
            std::filesystem::remove(exe_path, ec);
            return std::unexpected(std::format(
                "failed to read temp executable exit code (error {})",
                static_cast<unsigned long>(err)
            ));
        }

        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        output_pump.join();
        std::filesystem::remove(exe_path, ec);

        return static_cast<std::int64_t>(exit_code);
        #elif !defined(_WIN32) && SABLE_BACKEND_LINUX
        elf::ElfImageGenerator elf_gen;
        auto elf_bytes = elf_gen.generate({
            .code = result.code,
            .main_offset = result.main_offset.value(),
            .iat_fixups = result.iat_fixups,
            .debug_source = opts.debug_info ? std::string(opts.source) : std::string{},
            .line_map = opts.debug_info ? result.line_map : std::vector<LineMapEntry>{},
            .healing_mode = opts.healing_mode,
            .writable_text = result.needs_writable_text,
        });

        auto temp_dir = std::filesystem::temp_directory_path();
        std::string tmpl = (temp_dir / "sable_run_XXXXXX").string();
        std::vector<char> tmpl_buf(tmpl.begin(), tmpl.end());
        tmpl_buf.push_back('\0');
        int tmp_fd = ::mkstemp(tmpl_buf.data());
        if (tmp_fd < 0) {
            return std::unexpected("failed to create temp file for --run");
        }
        std::string elf_path(tmpl_buf.data());

        std::size_t written = 0;
        while (written < elf_bytes.size()) {
            ssize_t n = ::write(tmp_fd, elf_bytes.data() + written, elf_bytes.size() - written);
            if (n <= 0) {
                ::close(tmp_fd);
                ::unlink(elf_path.c_str());
                return std::unexpected(std::format("failed writing temp executable: {}", elf_path));
            }
            written += static_cast<std::size_t>(n);
        }
        ::fchmod(tmp_fd, 0755);
        ::close(tmp_fd);

        int pipefd[2]{-1, -1};
        if (::pipe(pipefd) != 0) {
            ::unlink(elf_path.c_str());
            return std::unexpected("failed to create output pipe for --run");
        }

        pid_t pid = ::fork();
        if (pid < 0) {
            ::close(pipefd[0]);
            ::close(pipefd[1]);
            ::unlink(elf_path.c_str());
            return std::unexpected("failed to fork for --run");
        }
        if (pid == 0) {
            ::close(pipefd[0]);
            ::dup2(pipefd[1], STDOUT_FILENO);
            ::dup2(pipefd[1], STDERR_FILENO);
            ::close(pipefd[1]);
            char* argv_exec[] = {elf_path.data(), nullptr};
            ::execv(elf_path.c_str(), argv_exec);
            ::_exit(127);
        }

        ::close(pipefd[1]);
        char buf[4096];
        for (;;) {
            ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
            if (n <= 0) break;
            std::cout.write(buf, n);
            std::cout.flush();
        }
        ::close(pipefd[0]);

        int status = 0;
        while (::waitpid(pid, &status, 0) < 0) {
            if (errno != EINTR) break;
        }
        ::unlink(elf_path.c_str());

        if (WIFEXITED(status)) {
            return static_cast<std::int64_t>(WEXITSTATUS(status));
        }
        if (WIFSIGNALED(status)) {
            return static_cast<std::int64_t>(128 + WTERMSIG(status));
        }
        return static_cast<std::int64_t>(1);
        #else
        return std::unexpected("execution not supported in this build configuration");
        #endif
    }

    std::expected<std::int64_t, std::string> compile_and_run(std::string_view source) {
        return compile_and_run({.source = source});
    }
};

// repl

class Repl {
public:
    void run() {
        std::println("Sable REPL v0.1");
        std::println("Type :help for help, :quit to exit");
        std::println("");

        std::string line;
        while (true) {
            std::print("sable> ");
            if (!std::getline(std::cin, line)) break;
            
            if (line.empty()) continue;
            
            if (line[0] == ':') {
                if (line == ":quit" || line == ":q") break;
                if (line == ":help" || line == ":h") {
                    print_help();
                    continue;
                }
                if (line == ":clear" || line == ":c") {
                    std::println("\033[2J\033[H");
                    continue;
                }
                std::println("Unknown command: {}", line);
                continue;
            }

            // wrap in main() so expressions can be evaluated directly
            std::string wrapped = std::format("fn main() -> i64 {{ return {}; }}", line);
            
            auto result = compiler_.compile_and_run(wrapped);
            if (result) {
                std::println("=> {}", *result);
            } else {
                std::println("Error: {}", result.error());
            }
        }
    }

private:
    Compiler compiler_;

    void print_help() {
        std::println("Commands:");
        std::println("  :help, :h   - Show this help");
        std::println("  :quit, :q   - Exit REPL");
        std::println("  :clear, :c  - Clear screen");
        std::println("");
        std::println("Enter any expression to evaluate it.");
        std::println("Examples:");
        std::println("  1 + 2 * 3");
        std::println("  42");
        std::println("  (10 + 5) / 3");
    }
};

} // namespace sable


