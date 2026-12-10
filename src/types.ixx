// Sable Programming Language
// Core Types Module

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

export module sable.types;

import std;

export namespace sable {

// ============================================================================
// PRIMITIVE TYPES
// ============================================================================

enum class PrimitiveType : std::uint8_t {
    Void,
    Bool,
    I8, I16, I32, I64, I128,
    U8, U16, U32, U64, U128,
    F32, F64,
    Ptr,        // Raw pointer (unsafe)
    Str,        // String slice
    Char,       // UTF-8 codepoint
};

enum class OutputKind : std::uint8_t {
    Raw,
    Exe,
    Dll,
    Elf,
    Uefi,
    Bios,
};

constexpr bool output_is_native_image(OutputKind kind) {
    return kind != OutputKind::Raw;
}

constexpr bool output_is_exe(OutputKind kind) {
    return kind == OutputKind::Exe;
}

constexpr bool output_is_dll(OutputKind kind) {
    return kind == OutputKind::Dll;
}

constexpr bool output_is_pe(OutputKind kind) {
    return kind == OutputKind::Exe || kind == OutputKind::Dll;
}

constexpr bool output_is_elf(OutputKind kind) {
    return kind == OutputKind::Elf;
}

constexpr bool output_is_uefi(OutputKind kind) {
    return kind == OutputKind::Uefi;
}

constexpr bool output_is_bios(OutputKind kind) {
    return kind == OutputKind::Bios;
}

constexpr bool output_is_freestanding(OutputKind kind) {
    return kind == OutputKind::Uefi || kind == OutputKind::Bios;
}

constexpr bool backend_enabled_windows = (SABLE_BACKEND_WINDOWS != 0);
constexpr bool backend_enabled_linux   = (SABLE_BACKEND_LINUX != 0);
constexpr bool backend_enabled_uefi    = (SABLE_BACKEND_UEFI != 0);

constexpr bool output_backend_enabled(OutputKind kind) {
    switch (kind) {
        case OutputKind::Raw:  return true;
        case OutputKind::Exe:
        case OutputKind::Dll:  return backend_enabled_windows;
        case OutputKind::Elf:  return backend_enabled_linux;
        case OutputKind::Uefi:
        case OutputKind::Bios: return backend_enabled_uefi;
        default:               return false;
    }
}

constexpr std::string_view output_kind_name(OutputKind kind) {
    switch (kind) {
        case OutputKind::Raw:  return "raw";
        case OutputKind::Exe:  return "exe";
        case OutputKind::Dll:  return "dll";
        case OutputKind::Elf:  return "elf";
        case OutputKind::Uefi: return "uefi";
        case OutputKind::Bios: return "bios";
        default:               return "unknown";
    }
}

constexpr std::string_view output_kind_extension(OutputKind kind) {
    switch (kind) {
        case OutputKind::Exe:  return ".exe";
        case OutputKind::Dll:  return ".dll";
        case OutputKind::Elf:  return "";
        case OutputKind::Uefi: return ".efi";
        case OutputKind::Bios: return ".bin";
        default:               return ".sable";
    }
}

constexpr OutputKind default_output_kind() {
#if defined(_WIN32)
    if constexpr (backend_enabled_windows) return OutputKind::Exe;
    if constexpr (backend_enabled_linux)   return OutputKind::Elf;
    if constexpr (backend_enabled_uefi)    return OutputKind::Uefi;
#else
    if constexpr (backend_enabled_linux)   return OutputKind::Elf;
    if constexpr (backend_enabled_windows) return OutputKind::Exe;
    if constexpr (backend_enabled_uefi)    return OutputKind::Uefi;
#endif
    return OutputKind::Raw;
}

// ============================================================================
// SHARED BACKEND RUNTIME TABLE CONTRACT (PE / ELF / UEFI / BIOS)
// ============================================================================

constexpr std::size_t iat_slot(std::size_t index) {
    return index * 8;
}

namespace iat_idx {
    constexpr std::size_t CreateThread          = 0;
    constexpr std::size_t AllocConsole          = 1;
    constexpr std::size_t SetConsoleTitleA      = 2;
    constexpr std::size_t GetStdHandle          = 3;
    constexpr std::size_t WriteConsoleA         = 4;
    constexpr std::size_t Sleep                 = 5;
    constexpr std::size_t GetTickCount64        = 6;
    constexpr std::size_t GetProcessHeap        = 7;
    constexpr std::size_t HeapAlloc             = 8;
    constexpr std::size_t HeapFree              = 9;
    constexpr std::size_t VirtualProtect        = 10;
    constexpr std::size_t VirtualAlloc          = 11;
    constexpr std::size_t VirtualFree           = 12;
    constexpr std::size_t GetModuleHandleA      = 13;
    constexpr std::size_t GetProcAddress        = 14;
    constexpr std::size_t AddVectoredExceptionHandler = 15;
    constexpr std::size_t RaiseException        = 16;
    constexpr std::size_t ReadConsoleA           = 17;
    constexpr std::size_t ExitProcess            = 18;
    constexpr std::size_t SetConsoleMode         = 19;
    constexpr std::size_t WaitForSingleObject    = 20;
    constexpr std::size_t WaitForMultipleObjects = 21;
    constexpr std::size_t GetSystemInfo          = 22;
    constexpr std::size_t CloseHandle            = 23;
    constexpr std::size_t CreateFileA            = 24;
    constexpr std::size_t ReadFile               = 25;
    constexpr std::size_t WriteFile              = 26;
    constexpr std::size_t GetFileSize            = 27;
    constexpr std::size_t LoadLibraryA           = 28;
    constexpr std::size_t GetCurrentProcessId    = 29;
    constexpr std::size_t CreateEventA           = 30;
    constexpr std::size_t SetEvent               = 31;
    constexpr std::size_t Count                  = 32;
}

namespace iat {
    constexpr std::size_t CreateThread          = iat_slot(iat_idx::CreateThread);
    constexpr std::size_t AllocConsole          = iat_slot(iat_idx::AllocConsole);
    constexpr std::size_t SetConsoleTitleA      = iat_slot(iat_idx::SetConsoleTitleA);
    constexpr std::size_t GetStdHandle          = iat_slot(iat_idx::GetStdHandle);
    constexpr std::size_t WriteConsoleA         = iat_slot(iat_idx::WriteConsoleA);
    constexpr std::size_t Sleep                 = iat_slot(iat_idx::Sleep);
    constexpr std::size_t GetTickCount64        = iat_slot(iat_idx::GetTickCount64);
    constexpr std::size_t GetProcessHeap        = iat_slot(iat_idx::GetProcessHeap);
    constexpr std::size_t HeapAlloc             = iat_slot(iat_idx::HeapAlloc);
    constexpr std::size_t HeapFree              = iat_slot(iat_idx::HeapFree);
    constexpr std::size_t VirtualProtect        = iat_slot(iat_idx::VirtualProtect);
    constexpr std::size_t VirtualAlloc          = iat_slot(iat_idx::VirtualAlloc);
    constexpr std::size_t VirtualFree           = iat_slot(iat_idx::VirtualFree);
    constexpr std::size_t GetModuleHandleA      = iat_slot(iat_idx::GetModuleHandleA);
    constexpr std::size_t GetProcAddress        = iat_slot(iat_idx::GetProcAddress);
    constexpr std::size_t AddVectoredExceptionHandler = iat_slot(iat_idx::AddVectoredExceptionHandler);
    constexpr std::size_t RaiseException        = iat_slot(iat_idx::RaiseException);
    constexpr std::size_t ReadConsoleA           = iat_slot(iat_idx::ReadConsoleA);
    constexpr std::size_t ExitProcess            = iat_slot(iat_idx::ExitProcess);
    constexpr std::size_t SetConsoleMode         = iat_slot(iat_idx::SetConsoleMode);
    constexpr std::size_t WaitForSingleObject    = iat_slot(iat_idx::WaitForSingleObject);
    constexpr std::size_t WaitForMultipleObjects = iat_slot(iat_idx::WaitForMultipleObjects);
    constexpr std::size_t GetSystemInfo          = iat_slot(iat_idx::GetSystemInfo);
    constexpr std::size_t CloseHandle            = iat_slot(iat_idx::CloseHandle);
    constexpr std::size_t CreateFileA            = iat_slot(iat_idx::CreateFileA);
    constexpr std::size_t ReadFile               = iat_slot(iat_idx::ReadFile);
    constexpr std::size_t WriteFile              = iat_slot(iat_idx::WriteFile);
    constexpr std::size_t GetFileSize            = iat_slot(iat_idx::GetFileSize);
    constexpr std::size_t LoadLibraryA           = iat_slot(iat_idx::LoadLibraryA);
    constexpr std::size_t GetCurrentProcessId    = iat_slot(iat_idx::GetCurrentProcessId);
    constexpr std::size_t CreateEventA           = iat_slot(iat_idx::CreateEventA);
    constexpr std::size_t SetEvent               = iat_slot(iat_idx::SetEvent);
}

struct IatFixup {
    std::size_t patch_site;
    std::size_t iat_offset;
};

struct LineMapEntry {
    std::uint32_t code_offset;
    std::uint32_t line;
};

// Fixed startup routine offsets shared between codegen and image backends
namespace startup_layout {
    constexpr std::size_t DLLMAIN_SIZE = 0x80;
    constexpr std::size_t THREAD_FUNC_SIZE = 0xA0;
    constexpr std::size_t PRINT_SIZE = 0x60;
    constexpr std::size_t SET_TITLE_SIZE = 0x20;
    constexpr std::size_t ALLOC_CONSOLE_SIZE = 0x20;
    constexpr std::size_t PRINT_HEX_SIZE = 0x200;

    // DLL offsets
    constexpr std::size_t DLL_PRINT_OFFSET = DLLMAIN_SIZE + THREAD_FUNC_SIZE;
    constexpr std::size_t DLL_SET_TITLE_OFFSET = DLL_PRINT_OFFSET + PRINT_SIZE;
    constexpr std::size_t DLL_ALLOC_CONSOLE_OFFSET = DLL_SET_TITLE_OFFSET + SET_TITLE_SIZE;
    constexpr std::size_t DLL_PRINT_HEX_OFFSET = DLL_ALLOC_CONSOLE_OFFSET + ALLOC_CONSOLE_SIZE;
    constexpr std::size_t DLL_CRASH_HANDLER_OFFSET = DLL_PRINT_HEX_OFFSET + PRINT_HEX_SIZE;

    // EXE & ELF offsets (compact 0x40 entry stub)
    constexpr std::size_t EXE_ENTRY_SIZE = 0x40;
    constexpr std::size_t EXE_PRINT_OFFSET = EXE_ENTRY_SIZE;
    constexpr std::size_t EXE_SET_TITLE_OFFSET = EXE_PRINT_OFFSET + PRINT_SIZE;
    constexpr std::size_t EXE_ALLOC_CONSOLE_OFFSET = EXE_SET_TITLE_OFFSET + SET_TITLE_SIZE;
    constexpr std::size_t EXE_PRINT_HEX_OFFSET = EXE_ALLOC_CONSOLE_OFFSET + ALLOC_CONSOLE_SIZE;
    constexpr std::size_t EXE_CRASH_HANDLER_OFFSET = EXE_PRINT_HEX_OFFSET + PRINT_HEX_SIZE;

    // Linux ELF compact startup offsets (tightly fitted to Linux syscall stubs)
    constexpr std::size_t ELF_ENTRY_SIZE = 0x20;
    constexpr std::size_t ELF_PRINT_SIZE = 0x30;
    constexpr std::size_t ELF_SET_TITLE_SIZE = 0x10;
    constexpr std::size_t ELF_ALLOC_CONSOLE_SIZE = 0x10;
    constexpr std::size_t ELF_PRINT_HEX_SIZE = 0x50;
    constexpr std::size_t ELF_PRINT_OFFSET = ELF_ENTRY_SIZE;
    constexpr std::size_t ELF_SET_TITLE_OFFSET = ELF_PRINT_OFFSET + ELF_PRINT_SIZE;
    constexpr std::size_t ELF_ALLOC_CONSOLE_OFFSET = ELF_SET_TITLE_OFFSET + ELF_SET_TITLE_SIZE;
    constexpr std::size_t ELF_PRINT_HEX_OFFSET = ELF_ALLOC_CONSOLE_OFFSET + ELF_ALLOC_CONSOLE_SIZE;
    constexpr std::size_t ELF_CRASH_HANDLER_OFFSET = ELF_PRINT_HEX_OFFSET + ELF_PRINT_HEX_SIZE;

    // UEFI & BIOS freestanding offsets
    constexpr std::size_t UEFI_ENTRY_SIZE = 0x100;
    constexpr std::size_t UEFI_PRINT_SIZE = 0x120;
    constexpr std::size_t UEFI_PRINT_OFFSET = UEFI_ENTRY_SIZE;
    constexpr std::size_t UEFI_SET_TITLE_OFFSET = UEFI_PRINT_OFFSET + UEFI_PRINT_SIZE;
    constexpr std::size_t UEFI_ALLOC_CONSOLE_OFFSET = UEFI_SET_TITLE_OFFSET + SET_TITLE_SIZE;
    constexpr std::size_t UEFI_PRINT_HEX_OFFSET = UEFI_ALLOC_CONSOLE_OFFSET + ALLOC_CONSOLE_SIZE;
    constexpr std::size_t UEFI_CRASH_HANDLER_OFFSET = UEFI_PRINT_HEX_OFFSET + PRINT_HEX_SIZE;

    constexpr std::size_t CRASH_HANDLER_SIZE_DEBUG = 0x1300;
    constexpr std::size_t REPL_HANDLER_SIZE_DEBUG = 0x800;
    constexpr std::size_t DEFAULT_STARTUP_CODE_SIZE = DLL_CRASH_HANDLER_OFFSET + CRASH_HANDLER_SIZE_DEBUG + REPL_HANDLER_SIZE_DEBUG;
}

constexpr std::string_view primitive_name(PrimitiveType t) {
    using enum PrimitiveType;
    switch (t) {
        case Void:  return "void";
        case Bool:  return "bool";
        case I8:    return "i8";
        case I16:   return "i16";
        case I32:   return "i32";
        case I64:   return "i64";
        case I128:  return "i128";
        case U8:    return "u8";
        case U16:   return "u16";
        case U32:   return "u32";
        case U64:   return "u64";
        case U128:  return "u128";
        case F32:   return "f32";
        case F64:   return "f64";
        case Ptr:   return "ptr";
        case Str:   return "str";
        case Char:  return "char";
        default:    return "???";
    }
}

constexpr std::size_t primitive_size(PrimitiveType t) {
    using enum PrimitiveType;
    switch (t) {
        case Void:  return 0;
        case Bool:  return 1;
        case I8:    return 1;
        case I16:   return 2;
        case I32:   return 4;
        case I64:   return 8;
        case I128:  return 16;
        case U8:    return 1;
        case U16:   return 2;
        case U32:   return 4;
        case U64:   return 8;
        case U128:  return 16;
        case F32:   return 4;
        case F64:   return 8;
        case Ptr:   return 8;
        case Str:   return 16;  // ptr + len
        case Char:  return 4;
        default:    return 0;
    }
}

// ============================================================================
// TYPE REPRESENTATION
// ============================================================================

struct Type;

struct ArrayType {
    std::unique_ptr<Type> element;
    std::optional<std::size_t> size;  // None = slice/dynamic
};

struct FunctionType {
    std::vector<std::unique_ptr<Type>> params;
    std::unique_ptr<Type> ret;
    bool is_variadic = false;
};

struct StructType {
    std::string name;
    std::vector<std::pair<std::string, std::unique_ptr<Type>>> fields;
};

struct PointerType {
    std::unique_ptr<Type> pointee;
    bool is_mut = false;
};

struct Type {
    std::variant<
        PrimitiveType,
        ArrayType,
        FunctionType,
        StructType,
        PointerType,
        std::string  // Named type (user-defined)
    > kind;

    bool is_primitive() const { 
        return std::holds_alternative<PrimitiveType>(kind); 
    }
    
    bool is_void() const {
        if (auto* p = std::get_if<PrimitiveType>(&kind)) {
            return *p == PrimitiveType::Void;
        }
        return false;
    }

    bool is_integer() const {
        if (auto* p = std::get_if<PrimitiveType>(&kind)) {
            switch (*p) {
                case PrimitiveType::I8:  case PrimitiveType::I16:
                case PrimitiveType::I32: case PrimitiveType::I64:
                case PrimitiveType::I128:
                case PrimitiveType::U8:  case PrimitiveType::U16:
                case PrimitiveType::U32: case PrimitiveType::U64:
                case PrimitiveType::U128:
                    return true;
                default:
                    return false;
            }
        }
        return false;
    }

    bool is_float() const {
        if (auto* p = std::get_if<PrimitiveType>(&kind)) {
            return *p == PrimitiveType::F32 || *p == PrimitiveType::F64;
        }
        return false;
    }

    bool is_signed() const {
        if (auto* p = std::get_if<PrimitiveType>(&kind)) {
            switch (*p) {
                case PrimitiveType::I8:  case PrimitiveType::I16:
                case PrimitiveType::I32: case PrimitiveType::I64:
                case PrimitiveType::I128:
                    return true;
                default:
                    return false;
            }
        }
        return false;
    }

    std::size_t size_bytes() const {
        if (auto* p = std::get_if<PrimitiveType>(&kind)) {
            return primitive_size(*p);
        }
        if (auto* arr = std::get_if<ArrayType>(&kind)) {
            if (arr->size) {
                std::size_t elem_size = arr->element->size_bytes();
                if (*arr->size != 0 && elem_size > (std::numeric_limits<std::size_t>::max)() / *arr->size) {
                    throw std::overflow_error("array size overflow in Type::size_bytes");
                }
                return elem_size * (*arr->size);
            }
            return 16; // slice = ptr + len
        }
        if (std::holds_alternative<PointerType>(kind)) {
            return 8;
        }
        if (std::holds_alternative<FunctionType>(kind)) {
            return 8; // function pointer
        }
        // struct size must be computed by the caller who knows field layout
        if (std::holds_alternative<StructType>(kind))
            throw std::logic_error("size_bytes called on struct - use field layout instead");
        if (std::holds_alternative<std::string>(kind))
            throw std::logic_error("size_bytes called on named type - resolve it first");
        return 0;
    }

    static Type make_primitive(PrimitiveType p) {
        return Type{ .kind = p };
    }

    static Type make_ptr(Type inner, bool is_mut = false) {
        return Type{ .kind = PointerType{ 
            .pointee = std::make_unique<Type>(std::move(inner)),
            .is_mut = is_mut 
        }};
    }

    Type clone() const {
        Type result;
        result.kind = std::visit([](const auto& v) -> decltype(kind) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, PrimitiveType>) {
                return v;
            } else if constexpr (std::is_same_v<T, ArrayType>) {
                return ArrayType{
                    .element = std::make_unique<Type>(v.element->clone()),
                    .size = v.size
                };
            } else if constexpr (std::is_same_v<T, FunctionType>) {
                FunctionType ft;
                for (const auto& param : v.params) {
                    ft.params.push_back(std::make_unique<Type>(param->clone()));
                }
                ft.ret = std::make_unique<Type>(v.ret->clone());
                ft.is_variadic = v.is_variadic;
                return ft;
            } else if constexpr (std::is_same_v<T, StructType>) {
                StructType st;
                st.name = v.name;
                for (const auto& [name, type] : v.fields) {
                    st.fields.emplace_back(name, std::make_unique<Type>(type->clone()));
                }
                return st;
            } else if constexpr (std::is_same_v<T, PointerType>) {
                return PointerType{
                    .pointee = std::make_unique<Type>(v.pointee->clone()),
                    .is_mut = v.is_mut
                };
            } else if constexpr (std::is_same_v<T, std::string>) {
                return v;
            }
        }, kind);
        return result;
    }
};

// ============================================================================
// SOURCE LOCATION
// ============================================================================

struct SourceLoc {
    std::uint32_t line = 1;
    std::uint32_t column = 1;
    std::uint32_t offset = 0;
    std::string file = "<unknown>";

    std::string to_string() const {
        return std::format("{}:{}:{}", file, line, column);
    }
};

struct SourceSpan {
    SourceLoc start;
    SourceLoc end;

    std::string to_string() const {
        return std::format("{}-{}:{}", start.to_string(), end.line, end.column);
    }
};

} // namespace sable


