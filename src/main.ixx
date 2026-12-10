// sable compiler entry point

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
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/stat.h>
#endif

export module main;

import sable;
#if SABLE_BACKEND_WINDOWS
import sable.pe;
#endif
#if SABLE_BACKEND_LINUX
import sable.elf;
#endif
#if SABLE_BACKEND_UEFI
import sable.uefi;
#endif
import sable.project;
import std;

void print_usage() {
    std::print("{}", R"(Sable Compiler v1.1

write code
compile to native x64
ship the exe or inject the dll

Usage:
  sable [options] <file.sb>
  sable repl
  sable build [path]
  sable inspect <file.sb> [--line N] [--json]

Output:
  default       native host executable (.exe on Windows, ELF64 on Linux)
  --exe         standalone Windows PE64 .exe
  --dll         native Windows PE64 .dll
  --elf         standalone Linux x86-64 ELF64 binary (alias: --linux)
  --uefi        bootable UEFI x86-64 .efi application (no OS)
  --bios        bootable legacy BIOS x86-64 raw disk image (.bin, no OS)
  --headless    disable interactive console/ANSI setup (CI / bare-metal)
  --run, -r     build a temporary native executable and run it
  --timings     print compile/build timing breakdown
  --quiet, -q   suppress normal compile output
  --fast        skip project discovery for single-file compiles
  --no-vectorize disable loop auto-vectorization

Warnings (off by default):
  -Wall                  enable every warning
  -W<name>               enable one warning (see -Wlist)
  -Wno-<name>            disable one warning
  -Wnone                 disable every warning
  -Werror                treat enabled warnings as errors
  -Wlist                 list every warning kind

Project:
  build         find sable.project and build it
  build <path>  build a specific sable.project
  inspect       compile a file fast and report function bytes/metadata

Help:
  --help, -h    show this message

The language surface can mix styles in one file:
  function int add(int a, int b) { return a + b }
  fn add(a: int, b: int) -> int { return a + b }
  int add(int a, int b) { return a + b }
  define function add with left as i64, right as i64 returning i64
      return left + right
  end function

Sable is not a vm and not an llvm front-end cosplay.
)");
}

void print_banner() {
    std::println(R"(
   _____       __    __     
  / ___/____ _/ /_  / /__   
  \__ \/ __ `/ __ \/ / _ \  
 ___/ / /_/ / /_/ / /  __/  
/____/\__,_/_.___/_/\___/             

 A Programming Language written from scratch
===========================================
)");
}

// returns empty string on success, error message on failure
[[nodiscard]] static std::string write_binary_file(const std::string& path, const std::uint8_t* data, std::size_t size) {
    auto output_path = std::filesystem::path(path);
    if (output_path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(output_path.parent_path(), ec);
        if (ec) {
            return std::format("cannot create output directory for '{}': {}", path, ec.message());
        }
    }

    std::ofstream out(path, std::ios::binary);
    if (!out) {
        return std::format("cannot write to '{}'", path);
    }
    out.write(reinterpret_cast<const char*>(data), size);
    out.close();
    if (!out) {
        return std::format("write failed for '{}'", path);
    }
    return {};
}

[[nodiscard]] static std::expected<std::string, std::string> read_text_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        return std::unexpected(std::format("cannot open file: {}", path.string()));
    }

    auto end = file.tellg();
    if (end < 0) {
        return std::unexpected(std::format("cannot size file: {}", path.string()));
    }

    std::string text(static_cast<std::size_t>(end), '\0');
    file.seekg(0, std::ios::beg);
    if (!text.empty()) {
        file.read(text.data(), static_cast<std::streamsize>(text.size()));
    }
    if (!file && !text.empty()) {
        return std::unexpected(std::format("cannot read file: {}", path.string()));
    }
    return text;
}

[[nodiscard]] static std::filesystem::path normalize_path(const std::filesystem::path& path) {
    std::error_code ec;
    auto canonical = std::filesystem::weakly_canonical(path, ec);
    if (!ec) {
        return canonical;
    }
    auto absolute = std::filesystem::absolute(path, ec);
    if (!ec) {
        return absolute;
    }
    return path;
}

static void push_unique_path(std::vector<std::string>& paths, const std::filesystem::path& path) {
    auto normalized = normalize_path(path).generic_string();
    if (normalized.empty()) {
        return;
    }
    if (std::find(paths.begin(), paths.end(), normalized) == paths.end()) {
        paths.push_back(std::move(normalized));
    }
}

[[nodiscard]] static std::vector<std::string> default_import_search_paths(const std::filesystem::path& compiler_exe) {
    static std::unordered_map<std::string, std::vector<std::string>> cache;
    std::vector<std::string> paths;
    auto normalized_compiler = normalize_path(compiler_exe).generic_string();
    if (auto it = cache.find(normalized_compiler); it != cache.end()) {
        return it->second;
    }
    auto dir = std::filesystem::path(normalized_compiler).parent_path();
    for (int i = 0; i < 8 && !dir.empty(); ++i) {
        auto candidate = dir / "stdlib";
        if (std::filesystem::exists(candidate / "mem.sb") || std::filesystem::exists(candidate / "mem.op")) {
            push_unique_path(paths, candidate);
        }
        auto parent = dir.parent_path();
        if (parent == dir) {
            break;
        }
        dir = parent;
    }
    cache[normalized_compiler] = paths;
    return paths;
}

[[nodiscard]] static std::optional<std::size_t> require_main_offset(
    const sable::Compiler::Result& result
) {
    if (result.main_offset) {
        return result.main_offset;
    }
    if (auto it = result.function_offsets.find("main"); it != result.function_offsets.end()) {
        return it->second;
    }
    return std::nullopt;
}

[[nodiscard]] static sable::OutputKind project_mode_to_output_kind(std::string_view mode) {
    if (mode == "dll") return sable::OutputKind::Dll;
    if (mode == "exe") return sable::OutputKind::Exe;
    if (mode == "elf" || mode == "linux") return sable::OutputKind::Elf;
    if (mode == "uefi" || mode == "efi") return sable::OutputKind::Uefi;
    if (mode == "bios") return sable::OutputKind::Bios;
    return sable::OutputKind::Raw;
}

struct GeneratedImage {
    std::vector<std::uint8_t> bytes;
    std::vector<std::string> warnings;
    std::string kind_label;
    std::string entry_desc;
    std::string timing_label;
    std::string warn_prefix;
    std::string error;
    bool executable_posix = false;
};

static GeneratedImage generate_native_image(
    sable::OutputKind output_kind,
    const sable::Compiler::Result& result,
    std::size_t main_offset,
    const std::string& debug_source,
    bool include_line_map,
    sable::ast::HealingMode healing_mode,
    bool validate)
{
    GeneratedImage img;
    auto line_map = include_line_map ? result.line_map : std::vector<sable::LineMapEntry>{};

    if (sable::output_is_pe(output_kind)) {
#if SABLE_BACKEND_WINDOWS
        sable::pe::PeImageGenerator pe_gen;
        img.bytes = pe_gen.generate({
            .code = result.code,
            .main_offset = main_offset,
            .alloc_console = sable::output_is_dll(output_kind),
            .iat_fixups = result.iat_fixups,
            .debug_source = debug_source,
            .line_map = line_map,
            .healing_mode = healing_mode,
            .output_kind = output_kind,
            .writable_text = result.needs_writable_text,
        });
        if (validate) {
            img.warnings = sable::pe::PeImageGenerator::validate_pe(img.bytes);
        }
        img.kind_label = sable::output_is_dll(output_kind) ? "DLL" : "EXE";
        img.entry_desc = sable::output_is_dll(output_kind) ? "DllMain -> calls main()" : "exe startup -> calls main()";
        img.timing_label = "driver.pe_generate";
        img.warn_prefix = "PE warning:";
#else
        img.error = "Windows PE backend is disabled in this compiler build (SABLE_BACKEND_WINDOWS=0)";
#endif
    } else if (sable::output_is_elf(output_kind)) {
#if SABLE_BACKEND_LINUX
        sable::elf::ElfImageGenerator elf_gen;
        img.bytes = elf_gen.generate({
            .code = result.code,
            .main_offset = main_offset,
            .iat_fixups = result.iat_fixups,
            .debug_source = debug_source,
            .line_map = line_map,
            .healing_mode = healing_mode,
            .writable_text = result.needs_writable_text,
        });
        if (validate) {
            img.warnings = sable::elf::ElfImageGenerator::validate_elf(img.bytes);
        }
        img.kind_label = "ELF";
        img.entry_desc = "_start -> calls main()";
        img.timing_label = "driver.elf_generate";
        img.warn_prefix = "ELF warning:";
        img.executable_posix = true;
#else
        img.error = "Linux ELF backend is disabled in this compiler build (SABLE_BACKEND_LINUX=0)";
#endif
    } else if (sable::output_is_uefi(output_kind)) {
#if SABLE_BACKEND_UEFI
        sable::uefi::UefiImageGenerator uefi_gen;
        img.bytes = uefi_gen.generate({
            .code = result.code,
            .main_offset = main_offset,
            .iat_fixups = result.iat_fixups,
            .writable_text = result.needs_writable_text,
        });
        if (validate) {
            img.warnings = sable::uefi::UefiImageGenerator::validate_uefi(img.bytes);
        }
        img.kind_label = "UEFI";
        img.entry_desc = "EfiMain -> calls main()";
        img.timing_label = "driver.uefi_generate";
        img.warn_prefix = "UEFI warning:";
#else
        img.error = "UEFI/BIOS backend is disabled in this compiler build (SABLE_BACKEND_UEFI=0)";
#endif
    } else if (sable::output_is_bios(output_kind)) {
#if SABLE_BACKEND_UEFI
        sable::uefi::BiosImageGenerator bios_gen;
        img.bytes = bios_gen.generate({
            .code = result.code,
            .main_offset = main_offset,
            .iat_fixups = result.iat_fixups,
            .writable_text = result.needs_writable_text,
        });
        if (validate) {
            img.warnings = sable::uefi::BiosImageGenerator::validate_bios(img.bytes);
        }
        img.kind_label = "BIOS";
        img.entry_desc = "MBR 0x7C00 -> 64-bit long mode -> calls main()";
        img.timing_label = "driver.bios_generate";
        img.warn_prefix = "BIOS warning:";
#else
        img.error = "UEFI/BIOS backend is disabled in this compiler build (SABLE_BACKEND_UEFI=0)";
#endif
    } else {
        img.error = std::format("unsupported native output kind '{}'", sable::output_kind_name(output_kind));
    }
    return img;
}

static void print_timing_block(std::string_view title, const std::vector<sable::TimingEntry>& timings) {
    if (timings.empty()) {
        return;
    }
    std::println("\n\033[1;95m{} timings:\033[0m", title);
    for (const auto& timing : timings) {
        std::println("  {:<30} {:>8.3f} ms", timing.name, timing.ms);
    }
}

[[nodiscard]] static std::string json_escape(std::string_view value) {
    std::string out;
    out.reserve(value.size() + 16);
    for (char ch : value) {
        switch (ch) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(ch) < 0x20) {
                    out += std::format("\\u{:04X}", static_cast<unsigned int>(static_cast<unsigned char>(ch)));
                } else {
                    out += ch;
                }
                break;
        }
    }
    return out;
}

[[nodiscard]] static std::string bytes_to_hex_string(std::span<const std::uint8_t> bytes) {
    if (bytes.empty()) {
        return {};
    }

    std::string out;
    out.reserve(bytes.size() * 3);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (i != 0) {
            out.push_back(' ');
        }
        out += std::format("{:02X}", bytes[i]);
    }
    return out;
}

[[nodiscard]] static std::string bytes_to_hex_dump(std::span<const std::uint8_t> bytes, std::size_t base_offset = 0) {
    if (bytes.empty()) {
        return "(no bytes)";
    }

    std::string out;
    for (std::size_t offset = 0; offset < bytes.size(); offset += 16) {
        auto slice = bytes.subspan(offset, std::min<std::size_t>(16, bytes.size() - offset));
        out += std::format("{:04X}  ", base_offset + offset);

        for (std::size_t i = 0; i < 16; ++i) {
            if (i < slice.size()) {
                out += std::format("{:02X}", slice[i]);
            } else {
                out += "  ";
            }
            if (i != 15) {
                out.push_back(' ');
            }
            if (i == 7) {
                out.push_back(' ');
            }
        }

        out += " |";
        for (std::uint8_t byte : slice) {
            out.push_back((byte >= 32 && byte <= 126) ? static_cast<char>(byte) : '.');
        }
        for (std::size_t i = slice.size(); i < 16; ++i) {
            out.push_back(' ');
        }
        out += "|\n";
    }
    return out;
}

[[nodiscard]] static const sable::FunctionArtifact* choose_inspect_function(
    const sable::Compiler::Result& result,
    const std::filesystem::path& file_path,
    std::optional<std::uint32_t> selected_line
) {
    const auto normalized_target = normalize_path(file_path).generic_string();
    const sable::FunctionArtifact* best = nullptr;

    for (const auto& fn : result.functions) {
        if (fn.is_extern || fn.code_size == 0) {
            continue;
        }
        auto normalized_source = normalize_path(fn.source_file).generic_string();
        if (!normalized_source.empty() && normalized_source != normalized_target) {
            continue;
        }

        if (!selected_line) {
            if (fn.name == "main") {
                return &fn;
            }
            if (!best) {
                best = &fn;
            }
            continue;
        }

        const auto line = *selected_line;
        const auto start = fn.source_line_start;
        const auto end = fn.source_line_end == 0 ? fn.source_line_start : fn.source_line_end;
        if (line < start || line > end) {
            continue;
        }

        if (!best) {
            best = &fn;
            continue;
        }

        const auto best_span = (best->source_line_end == 0 ? best->source_line_start : best->source_line_end) - best->source_line_start;
        const auto fn_span = end - start;
        if (fn_span <= best_span) {
            best = &fn;
        }
    }

    return best;
}

[[nodiscard]] int inspect_file(const std::string& filename, std::optional<std::uint32_t> selected_line, bool json_output, bool timings, const std::filesystem::path& compiler_exe) {
    auto source_result = read_text_file(filename);
    if (!source_result) {
        if (json_output) {
            std::println(R"({{"success":false,"error":"cannot open file"}})");
        } else {
            std::print(std::cerr, "\033[1;91merror\033[0m: cannot open file: \033[1m{}\033[0m\n", filename);
        }
        return 1;
    }
    std::string source = std::move(*source_result);

    sable::Compiler compiler;
    auto import_search_paths = default_import_search_paths(compiler_exe);
    auto source_path = normalize_path(filename);
    auto source_root = source_path.has_parent_path() ? source_path.parent_path().generic_string() : std::string{};

    if (source_path.has_parent_path()) {
        if (auto project_file = sable::find_project_file(source_path.parent_path())) {
            if (auto config_result = sable::load_project(*project_file)) {
                const auto& config = *config_result;
                source_root = std::filesystem::weakly_canonical(config.project_dir).string();
                for (const auto& include_path : config.includes) {
                    if (std::find(import_search_paths.begin(), import_search_paths.end(), include_path) == import_search_paths.end()) {
                        import_search_paths.push_back(include_path);
                    }
                }
            }
        }
    }

    auto result = compiler.compile({
        .source = source,
        .filename = filename,
        .project_root = source_root,
        .import_search_paths = import_search_paths,
        .output_kind = sable::default_output_kind(),
        .healing_mode = sable::ast::HealingMode::Off,
        .debug_info = false,
        .collect_line_map = true,
        .collect_function_artifacts = true,
        .collect_timings = timings,
    });

    if (!result.success) {
        if (json_output) {
            std::string joined;
            for (std::size_t i = 0; i < result.errors.size(); ++i) {
                if (i != 0) joined += "\n";
                joined += result.errors[i];
            }
            std::println("{{\"success\":false,\"error\":\"{}\"}}", json_escape(joined));
        } else {
            for (const auto& err : result.errors) {
                std::println("{}", err);
            }
        }
        return 1;
    }

    const auto* selected_fn = choose_inspect_function(result, source_path, selected_line);

    if (!json_output) {
        std::println("Compiled {} bytes", result.code.size());
        if (selected_fn) {
            std::println("Selected function: {} ({} bytes)", selected_fn->name, selected_fn->code_size);
            auto start = selected_fn->code_offset;
            if (start > result.code.size()) {
                start = result.code.size();
            }
            auto remaining = result.code.size() - start;
            auto size = selected_fn->code_size;
            if (size > remaining) {
                size = remaining;
            }
            auto bytes = std::span<const std::uint8_t>(result.code).subspan(start, size);
            std::print("{}", bytes_to_hex_dump(bytes, start));
        }
        return 0;
    }

    std::print("{{\"success\":true,\"file\":\"{}\",\"line\":{},\"code_size\":{},\"code_hex\":\"{}\",\"line_map\":[",
        json_escape(source_path.generic_string()),
        selected_line.value_or(0),
        result.code.size(),
        json_escape(bytes_to_hex_string(result.code)));

    for (std::size_t i = 0; i < result.line_map.size(); ++i) {
        const auto& entry = result.line_map[i];
        if (i != 0) std::print(",");
        std::print("{{\"code_offset\":{},\"line\":{}}}", entry.code_offset, entry.line);
    }

    std::print("],\"functions\":[");

    for (std::size_t i = 0; i < result.functions.size(); ++i) {
        const auto& fn = result.functions[i];
        if (i != 0) std::print(",");
        std::print(
            "{{\"name\":\"{}\",\"source_file\":\"{}\",\"source_line_start\":{},\"source_line_end\":{},\"code_offset\":{},\"code_size\":{},\"is_extern\":{}}}",
            json_escape(fn.name),
            json_escape(normalize_path(fn.source_file).generic_string()),
            fn.source_line_start,
            fn.source_line_end,
            fn.code_offset,
            fn.code_size,
            fn.is_extern ? "true" : "false"
        );
    }

    std::print("],\"selected_function\":");
    if (!selected_fn) {
        std::print("null");
    } else {
        auto safe_offset = selected_fn->code_offset;
        if (safe_offset > result.code.size()) {
            safe_offset = result.code.size();
        }
        auto safe_size = selected_fn->code_size;
        auto remaining = result.code.size() - safe_offset;
        if (safe_size > remaining) {
            safe_size = remaining;
        }
        auto bytes = std::span<const std::uint8_t>(result.code).subspan(safe_offset, safe_size);
        std::vector<sable::LineMapEntry> selected_line_map;
        for (const auto& entry : result.line_map) {
            if (entry.code_offset < safe_offset) {
                continue;
            }
            if (entry.code_offset >= safe_offset + safe_size) {
                continue;
            }
            selected_line_map.push_back(entry);
        }
        std::print(
            "{{\"name\":\"{}\",\"source_file\":\"{}\",\"source_line_start\":{},\"source_line_end\":{},\"code_offset\":{},\"code_size\":{},\"bytes_hex\":\"{}\",\"hex_dump\":\"{}\",\"line_map\":[",
            json_escape(selected_fn->name),
            json_escape(normalize_path(selected_fn->source_file).generic_string()),
            selected_fn->source_line_start,
            selected_fn->source_line_end,
            selected_fn->code_offset,
            selected_fn->code_size,
            json_escape(bytes_to_hex_string(bytes)),
            json_escape(bytes_to_hex_dump(bytes, selected_fn->code_offset))
        );
        for (std::size_t i = 0; i < selected_line_map.size(); ++i) {
            const auto& entry = selected_line_map[i];
            if (i != 0) {
                std::print(",");
            }
            std::print("{{\"code_offset\":{},\"line\":{}}}", entry.code_offset, entry.line);
        }
        std::print("]}}");
    }
    std::println("}}");
    return 0;
}

[[nodiscard]] int run_file(const std::string& filename, bool run_immediately, sable::OutputKind output_kind, bool quiet, bool timings, bool fast_mode, const std::filesystem::path& compiler_exe, bool vectorize_cli = true, sable::warnings::WarningPolicy warning_policy = {}, const std::string& output_override = {}) {
    auto now = [] { return std::chrono::steady_clock::now(); };
    auto elapsed_ms = [](auto start, auto end) {
        return std::chrono::duration<double, std::milli>(end - start).count();
    };
    auto total_start = now();
    std::vector<sable::TimingEntry> stage_timings;
    auto add_stage_timing = [&](std::string_view name, double ms) {
        stage_timings.push_back(sable::TimingEntry{
            .name = std::string(name),
            .ms = ms
        });
    };

    auto read_start = now();
    auto source_result = read_text_file(filename);
    if (!source_result) {
        std::print(std::cerr, "\033[1;91merror\033[0m: cannot open file: \033[1m{}\033[0m\n", filename);
        return 1;
    }
    std::string source = std::move(*source_result);
    if (timings) {
        add_stage_timing("driver.read_source", elapsed_ms(read_start, now()));
    }

    sable::Compiler compiler;
    auto import_search_paths = default_import_search_paths(compiler_exe);
    auto source_path = normalize_path(filename);
    auto source_root = source_path.has_parent_path() ? source_path.parent_path().generic_string() : std::string{};
    bool project_debug = false;
    auto project_healing = sable::ast::HealingMode::Off;
    bool project_vectorize = vectorize_cli;

    auto discovery_start = now();
    if (!fast_mode && source_path.has_parent_path()) {
        if (auto project_file = sable::find_project_file(source_path.parent_path())) {
            if (auto config_result = sable::load_project(*project_file)) {
                const auto& config = *config_result;
                source_root = std::filesystem::weakly_canonical(config.project_dir).string();
                project_debug = config.debug;
                project_healing = config.healing.value_or(sable::ast::HealingMode::Off);
                project_vectorize = config.vectorize && vectorize_cli;
                for (const auto& include_path : config.includes) {
                    if (std::find(import_search_paths.begin(), import_search_paths.end(), include_path) == import_search_paths.end()) {
                        import_search_paths.push_back(include_path);
                    }
                }
            }
        }
    }
    if (timings) {
        add_stage_timing("driver.project_discovery", elapsed_ms(discovery_start, now()));
    }

    if (run_immediately) {
        auto compile_run_start = now();
        auto result = compiler.compile_and_run({
            .source = source,
            .filename = filename,
            .project_root = source_root,
            .import_search_paths = import_search_paths,
            .healing_mode = project_healing,
            .debug_info = project_debug,
            .collect_timings = timings,
            .collect_function_offsets = !quiet,
            .vectorize = project_vectorize,
            .warning_policy = warning_policy,
        });
        if (timings) {
            add_stage_timing("driver.compile_and_run", elapsed_ms(compile_run_start, now()));
            add_stage_timing("driver.total", elapsed_ms(total_start, now()));
            print_timing_block("driver", stage_timings);
        }
        if (result) {
            std::println("Program returned: {}", *result);
            return 0;
        } else {
            std::print(std::cerr, "\033[1;91merror\033[0m: {}\n", result.error());
            return 1;
        }
    } else {
        auto compile_start = now();
        auto result = compiler.compile({
            .source = source,
            .filename = filename,
            .project_root = source_root,
            .import_search_paths = import_search_paths,
            .output_kind = output_kind,
            .healing_mode = project_healing,
            .debug_info = project_debug,
            .collect_timings = timings,
            .collect_function_offsets = !quiet,
            .vectorize = project_vectorize,
            .warning_policy = warning_policy,
        });
        if (timings) {
            add_stage_timing("driver.compile_call", elapsed_ms(compile_start, now()));
        }
        if (result.success) {
            for (const auto& warning : result.warnings) {
                std::print(std::cerr, "\033[1;93mwarning:\033[0m {}\n", warning);
            }
            std::string outname = output_override;
            if (outname.empty()) {
                outname = filename;
                if (outname.ends_with(".sb") || outname.ends_with(".op")) {
                    outname = outname.substr(0, outname.size() - 3);
                }
                outname += std::string(sable::output_kind_extension(output_kind));
            }
            auto main_offset = require_main_offset(result);
            if (!main_offset) {
                std::print(std::cerr, "\033[1;91merror\033[0m: no 'main' function found; cannot generate a {} entry point\n",
                    sable::output_kind_name(output_kind));
                return 1;
            }

            auto img_start = now();
            auto img = generate_native_image(
                output_kind,
                result,
                *main_offset,
                project_debug ? source : std::string{},
                project_debug,
                project_healing,
                !quiet);
            if (!img.error.empty()) {
                std::print(std::cerr, "\033[1;91merror\033[0m: {}\n", img.error);
                return 1;
            }
            if (timings) {
                add_stage_timing(img.timing_label, elapsed_ms(img_start, now()));
            }
            if (!quiet) {
                for (const auto& err : img.warnings) {
                    std::println("\033[1;93m{}\033[0m {}", img.warn_prefix, err);
                }
            }

            auto write_start = now();
            auto write_err = write_binary_file(outname, img.bytes.data(), img.bytes.size());
            if (!write_err.empty()) {
                std::print(std::cerr, "\033[1;91merror\033[0m: {}\n", write_err);
                return 1;
            }
#ifndef _WIN32
            if (img.executable_posix) {
                ::chmod(outname.c_str(), 0755);
            }
#endif
            if (timings) {
                add_stage_timing("driver.write_binary", elapsed_ms(write_start, now()));
            }

            if (!quiet) {
                std::println("Generated {}: {} ({} bytes)", img.kind_label, outname, img.bytes.size());
                std::println("  Entry point: {}", img.entry_desc);
                if (sable::output_is_dll(output_kind)) {
                    std::println("  Inject with LoadLibrary or any injector");
                }
            }
            
            if (!quiet) {
                std::println("Functions:");
                for (const auto& [name, offset] : result.function_offsets) {
                    std::println("  {} @ 0x{:x}", name, offset);
                }
            }

            if (timings) {
                add_stage_timing("driver.total", elapsed_ms(total_start, now()));
                print_timing_block("driver", stage_timings);
            }

            return 0;
        } else {
            if (result.errors.empty()) {
                std::print(std::cerr, "\033[1;91minternal error\033[0m: compilation failed without a diagnostic\n");
                return 1;
            }
            for (const auto& err : result.errors) {
                // try to extract file:line:col from error string
                std::print(std::cerr, "{}\n", err);
                
                std::size_t first_colon = err.find(':');
                if (first_colon != std::string::npos) {
                    std::size_t second_colon = err.find(':', first_colon + 1);
                    if (second_colon != std::string::npos) {
                        try {
                            std::size_t line_num = std::stoull(err.substr(first_colon + 1, second_colon - first_colon - 1));
                            std::string src_line = sable::get_source_line(source, line_num);
                            if (!src_line.empty()) {
                                std::string line_str = std::format("{}", line_num);
                                std::string padding(line_str.size(), ' ');
                                std::print(std::cerr, " {} \033[34m|\033[0m\n", padding);
                                std::print(std::cerr, " \033[34m{}\033[0m \033[34m|\033[0m {}\n", line_str, src_line);
                                
                                std::size_t third_colon = err.find(':', second_colon + 1);
                                if (third_colon != std::string::npos) {
                                    std::size_t col = std::stoull(err.substr(second_colon + 1, third_colon - second_colon - 1));
                                    std::string spaces(col > 0 ? col - 1 : 0, ' ');
                                    std::print(std::cerr, " {} \033[34m|\033[0m {}\033[91m^\033[0m\n", padding, spaces);
                                }
                            }
                        } catch (...) {
                        }
                    }
                }
                std::print(std::cerr, "\n");
            }
            return 1;
        }
    }
}

[[nodiscard]] int build_project(std::optional<std::string> project_path_arg, bool timings, const std::filesystem::path& compiler_exe, sable::warnings::WarningPolicy warning_policy = {}) {
    auto now = [] { return std::chrono::steady_clock::now(); };
    auto elapsed_ms = [](auto start, auto end) {
        return std::chrono::duration<double, std::milli>(end - start).count();
    };
    auto total_start = now();
    std::vector<sable::TimingEntry> stage_timings;
    auto add_stage_timing = [&](std::string_view name, double ms) {
        stage_timings.push_back(sable::TimingEntry{
            .name = std::string(name),
            .ms = ms
        });
    };

    std::filesystem::path project_file;
    
    if (project_path_arg) {
        project_file = *project_path_arg;
    } else {
        auto found = sable::find_project_file(std::filesystem::current_path());
        if (!found) {
            std::print(std::cerr, "\033[1;91merror\033[0m: no sable.project found in current directory or parents\n");
            return 1;
        }
        project_file = *found;
    }
    
    std::println("Loading project: {}", project_file.string());
    
    auto load_project_start = now();
    auto config_result = sable::load_project(project_file);
    if (timings) {
        add_stage_timing("driver.load_project", elapsed_ms(load_project_start, now()));
    }
    if (!config_result) {
        std::print(std::cerr, "\033[1;91merror\033[0m: {}\n", config_result.error());
        return 1;
    }
    
    auto config = std::move(*config_result);
    
    if (config.entry.empty()) {
        std::print(std::cerr, "\033[1;91merror\033[0m: project must specify an 'entry' file\n");
        return 1;
    }
    
    std::println("Project: {} ({})", config.name, config.mode);
    std::println("Entry: {}", config.entry);
    
    std::filesystem::path entry_path = config.project_dir / config.entry;
    auto source_result = read_text_file(entry_path);
    if (!source_result) {
        std::print(std::cerr, "\033[1;91merror\033[0m: cannot read entry file: {}\n", entry_path.string());
        return 1;
    }
    auto read_start = now();
    std::string source = std::move(*source_result);
    if (timings) {
        add_stage_timing("driver.read_source", elapsed_ms(read_start, now()));
    }
    std::vector<std::string> import_search_paths = default_import_search_paths(compiler_exe);
    for (const auto& include_path : config.includes) {
        import_search_paths.push_back(include_path);
    }
    std::string project_root = std::filesystem::weakly_canonical(config.project_dir).string();
    
    sable::Compiler compiler;
    auto output_kind = project_mode_to_output_kind(config.mode);
    if (!sable::output_is_native_image(output_kind)) {
        std::print(std::cerr, "\033[1;91merror\033[0m: invalid project mode '{}'; expected 'exe', 'dll', 'elf', 'uefi', or 'bios'\n", config.mode);
        return 1;
    }
    auto compile_start = now();
    auto result = compiler.compile({
        .source = source,
        .filename = entry_path.string(),
        .project_root = project_root,
        .import_search_paths = import_search_paths,
        .output_kind = output_kind,
        .healing_mode = config.healing.value_or(sable::ast::HealingMode::Off),
        .debug_info = config.debug,
        .collect_timings = timings,
        .vectorize = config.vectorize,
        .warning_policy = warning_policy,
    });
    if (timings) {
        add_stage_timing("driver.compile_call", elapsed_ms(compile_start, now()));
    }
    
    if (result.success) {
        for (const auto& warning : result.warnings) {
            std::print(std::cerr, "\033[1;93mwarning:\033[0m {}\n", warning);
        }
        std::string outname = config.output;
        if (outname.empty()) {
            outname = config.name;
            outname += std::string(sable::output_kind_extension(output_kind));
        }
        
        std::filesystem::path output_path = config.project_dir / outname;
        
        if (sable::output_is_native_image(output_kind)) {
            auto main_offset = require_main_offset(result);
            if (!main_offset) {
                std::print(std::cerr, "\033[1;91merror\033[0m: no 'main' function found; cannot generate a {} entry point\n",
                    sable::output_is_exe(output_kind) ? "program" : "DLL");
                return 1;
            }
            
            std::string debug_source = config.debug ? source : "";
            
            auto img_start = now();
            auto img = generate_native_image(
                output_kind,
                result,
                *main_offset,
                debug_source,
                config.debug,
                config.healing.value_or(sable::ast::HealingMode::Off),
                true);
            if (!img.error.empty()) {
                std::print(std::cerr, "\033[1;91merror\033[0m: {}\n", img.error);
                return 1;
            }
            if (timings) {
                add_stage_timing(img.timing_label, elapsed_ms(img_start, now()));
            }
            for (const auto& err : img.warnings) {
                std::println("\033[1;93m{}\033[0m {}", img.warn_prefix, err);
            }
            
            auto write_start = now();
            auto write_err = write_binary_file(output_path.string(), img.bytes.data(), img.bytes.size());
            if (!write_err.empty()) {
                std::print(std::cerr, "\033[1;91merror\033[0m: {}\n", write_err);
                return 1;
            }
#ifndef _WIN32
            if (img.executable_posix) {
                ::chmod(output_path.string().c_str(), 0755);
            }
#endif
            if (timings) {
                add_stage_timing("driver.write_binary", elapsed_ms(write_start, now()));
            }
            
            std::println("\n\033[1;92mBuild successful!\033[0m");
            std::println("Output: {} ({} bytes)", output_path.string(), img.bytes.size());
            std::println("Entry point: {}", img.entry_desc);
            if (config.debug) {
                std::println("\033[1;93mDebug mode:\033[0m Source in .src, line map in .srcmap ({} entries)", result.line_map.size());
            }
        } else {
            auto write_err = write_binary_file(output_path.string(), result.code.data(), result.code.size());
            if (!write_err.empty()) {
                std::print(std::cerr, "\033[1;91merror\033[0m: {}\n", write_err);
                return 1;
            }
            
            std::println("\n\033[1;92mBuild successful!\033[0m");
            std::println("Output: {} ({} bytes)", output_path.string(), result.code.size());
        }
        
        std::println("Functions:");
        for (const auto& [name, offset] : result.function_offsets) {
            std::println("  {} @ 0x{:x}", name, offset);
        }

        if (timings) {
            add_stage_timing("driver.total", elapsed_ms(total_start, now()));
            print_timing_block("driver", stage_timings);
        }

        return 0;
    } else {
        std::println("\n\033[1;91mBuild failed!\033[0m");
        for (const auto& err : result.errors) {
            std::print(std::cerr, "{}\n", err);
        }
        return 1;
    }
}

export int main(int argc, char* argv[]) {
    try {
        bool headless = false;
        for (int i = 1; i < argc; ++i) {
            if (std::string_view(argv[i]) == "--headless") {
                headless = true;
                break;
            }
        }
#ifdef _WIN32
        // enable ansi escape codes on windows when not headless
        if (!headless) {
            HANDLE stdout_handle = GetStdHandle(STD_OUTPUT_HANDLE);
            DWORD console_mode = 0;
            if (stdout_handle != INVALID_HANDLE_VALUE && GetConsoleMode(stdout_handle, &console_mode)) {
                SetConsoleMode(stdout_handle, console_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
            }
        }
#else
        (void)headless;
#endif

        if (argc < 2) {
            print_usage();
            return 0;
        }

        std::string command = argv[1];

        auto compiler_exe = normalize_path(argv[0]);

        if (command == "--help" || command == "-h") {
            print_usage();
            return 0;
        }

        if (command == "repl") {
            print_banner();
            sable::Repl repl;
            repl.run();
            return 0;
        }

        if (command == "build") {
            std::optional<std::string> project_path;
            bool timings = false;
            if (argc > 2) {
                for (int i = 2; i < argc; ++i) {
                    std::string arg = argv[i];
                    if (arg == "--timings") {
                        timings = true;
                    } else if (!arg.starts_with("-") && !project_path) {
                        project_path = arg;
                    }
                }
            }
            return build_project(project_path, timings, compiler_exe);
        }

        if (command == "inspect") {
            std::string filename;
            std::optional<std::uint32_t> selected_line;
            bool json_output = false;
            bool timings = false;

            for (int i = 2; i < argc; ++i) {
                std::string arg = argv[i];
                if (arg == "--json") {
                    json_output = true;
                } else if (arg == "--timings") {
                    timings = true;
                } else if (arg == "--line" && i + 1 < argc) {
                    selected_line = static_cast<std::uint32_t>(std::stoul(argv[++i]));
                } else if (!arg.starts_with("-") && filename.empty()) {
                    filename = arg;
                }
            }

            if (filename.empty()) {
                std::println(std::cerr, "Error: no input file specified for inspect");
                return 1;
            }

            return inspect_file(filename, selected_line, json_output, timings, compiler_exe);
        }

        bool run = false;
        bool quiet = false;
        bool timings = false;
        bool fast_mode = false;
        bool vectorize = true;
        auto output_kind = sable::default_output_kind();
        std::string filename;
        std::string output_override;

        sable::warnings::WarningPolicy warning_policy;
        bool warnings_enabled = false;
        bool treat_warnings_as_errors = false;
        bool pending_all_warnings = false;   // -Wall seen, apply after loop

        for (int i = 1; i < argc; ++i) {
            std::string arg = argv[i];
            if (arg == "--run" || arg == "-r") {
                run = true;
            } else if (arg == "--timings") {
                timings = true;
            } else if (arg == "--fast") {
                fast_mode = true;
            } else if (arg == "--quiet" || arg == "-q") {
                quiet = true;
            } else if (arg == "--exe") {
                output_kind = sable::OutputKind::Exe;
            } else if (arg == "--dll") {
                output_kind = sable::OutputKind::Dll;
            } else if (arg == "--elf" || arg == "--linux") {
                output_kind = sable::OutputKind::Elf;
            } else if (arg == "--uefi" || arg == "--efi") {
                output_kind = sable::OutputKind::Uefi;
            } else if (arg == "--bios") {
                output_kind = sable::OutputKind::Bios;
            } else if ((arg == "-o" || arg == "--output") && i + 1 < argc) {
                output_override = argv[++i];
            } else if (arg == "--headless") {
                // handled above
            } else if (arg == "--no-vectorize" || arg == "--no-simd") {
                vectorize = false;
            } else if (arg == "-Werror") {
                treat_warnings_as_errors = true;
            } else if (arg == "-Wall") {
                warnings_enabled = true;
                pending_all_warnings = true;
            } else if (arg == "-Wnone" || arg == "-Wno-all") {
                warning_policy.disable_all();
                warnings_enabled = false;
                pending_all_warnings = false;
            } else if (arg == "-Whelp" || arg == "-Wlist") {
                std::println("warning kinds (use -W<name> / -Wno-<name>):");
                for (std::uint8_t k = 0; k < static_cast<std::uint8_t>(sable::warnings::WarningKind::Count); ++k) {
                    auto kind = static_cast<sable::warnings::WarningKind>(k);
                    std::println("  -W{:<24} {}", sable::warnings::warning_name(kind),
                                 sable::warnings::warning_description(kind));
                }
                std::println("  -Wall                    enable every warning");
                std::println("  -Wnone                   disable every warning");
                std::println("  -Werror                  treat enabled warnings as errors");
                return 0;
            } else if (arg.starts_with("-Wno-")) {
                auto name = std::string_view(arg).substr(5);
                if (name == "all") {
                    warning_policy.disable_all();
                    warnings_enabled = false;
                    pending_all_warnings = false;
                } else if (auto kind = sable::warnings::parse_warning_name(name)) {
                    warning_policy.set(*kind, sable::warnings::WarningLevel::Allow);
                } else {
                    std::print(std::cerr, "\033[1;91merror\033[0m: unknown warning '{}' (try -Wlist)\n", name);
                    return 1;
                }
            } else if (arg.starts_with("-W")) {
                auto name = std::string_view(arg).substr(2);
                if (auto kind = sable::warnings::parse_warning_name(name)) {
                    warning_policy.set(*kind, sable::warnings::WarningLevel::Warn);
                    warnings_enabled = true;
                } else {
                    std::print(std::cerr, "\033[1;91merror\033[0m: unknown warning '{}' (try -Wlist)\n", name);
                    return 1;
                }
            } else if (!arg.starts_with("-")) {
                filename = arg;
            }
        }

        // -Wall first, then any explicit -Wno-<name> applied in the loop survives
        if (pending_all_warnings) {
            warning_policy.enable_all();
        }
        if (treat_warnings_as_errors) {
            warning_policy.set_all_level(sable::warnings::WarningLevel::Error);
        }
        (void)warnings_enabled;

        if (filename.empty()) {
            std::println(std::cerr, "Error: no input file specified");
            return 1;
        }

        return run_file(filename, run, output_kind, quiet, timings, fast_mode, compiler_exe, vectorize, warning_policy, output_override);
    } catch (const std::exception& ex) {
        std::print(std::cerr, "\033[1;91minternal error\033[0m: uncaught exception: {}\n", ex.what());
        return 1;
    } catch (...) {
        std::print(std::cerr, "\033[1;91minternal error\033[0m: uncaught non-standard exception\n");
        return 1;
    }
}

namespace opus = sable;
