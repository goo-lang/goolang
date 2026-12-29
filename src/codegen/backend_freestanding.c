// The symbols that a freestanding object refers to.
#include "src/codegen/backend_internal.h"

#include "freestanding.h"
#include "src/codegen/extern_symbols.h"

#include <stdint.h>
#include <string.h>

static uint64_t read_field(const char* object, size_t offset, size_t width) {
    uint64_t value = 0;
    for (size_t i = 0; i < width; i++) {
        value |= (uint64_t)(unsigned char)object[offset + i] << (8U * i);
    }
    return value;
}

// Where ELF keeps the fields that this file reads. Each target is little endian.
typedef struct ElfLayout {
    size_t word;            // bytes of an address or an offset
    size_t section_offset;  // in the file header
    size_t section_size;
    size_t section_count;
    size_t offset;          // in a section header
    size_t size;
    size_t link;
    size_t symbol_size;
    size_t symbol_section;  // in a symbol
} ElfLayout;

static const ElfLayout k_elf32 = {4, 0x20, 0x2E, 0x30, 0x10, 0x14, 0x18, 16, 14};
static const ElfLayout k_elf64 = {8, 0x28, 0x3A, 0x3C, 0x18, 0x20, 0x28, 24, 6};

static bool is_in(const char* const* names, const char* name) {
    for (size_t i = 0; names && names[i]; i++) {
        if (strcmp(names[i], name) == 0) {
            return true;
        }
    }
    return false;
}

static const char* const k_hooks[] = {
    "goo_panic", "goo_panic_n", "goo_bounds_fail", "goo_slice_bounds_fail", "goo_nil_deref_fail", NULL,
};

bool freestanding_check_object(CodeGenerator* codegen, const char* object, size_t size) {
    const uint64_t magic = 0x464C457FU;  // 0x7F and "ELF"
    if ((size < 0x40U) || (read_field(object, 0, 4) != magic)) {
        codegen_error(codegen, (Position){0}, "internal: the freestanding object is not an ELF file");
        return false;
    }
    const uint64_t symbol_table = 2;  // SHT_SYMTAB
    const ElfLayout* elf = (read_field(object, 4, 1) == 1U) ? &k_elf32 : &k_elf64;
    const size_t sections = (size_t)read_field(object, elf->section_offset, elf->word);
    const size_t header = (size_t)read_field(object, elf->section_size, 2);
    const size_t count = (size_t)read_field(object, elf->section_count, 2);
    bool found = false;
    bool ok = true;
    for (size_t i = 0; i < count; i++) {
        const size_t section = sections + (i * header);
        if (read_field(object, section + 4U, 4) != symbol_table) {
            continue;
        }
        found = true;
        const size_t strings_section = sections + ((size_t)read_field(object, section + elf->link, 4) * header);
        const char* names = &object[read_field(object, strings_section + elf->offset, elf->word)];
        const size_t first = (size_t)read_field(object, section + elf->offset, elf->word);
        const size_t end = first + (size_t)read_field(object, section + elf->size, elf->word);
        // The first symbol is a null entry.
        for (size_t symbol = first + elf->symbol_size; symbol < end; symbol += elf->symbol_size) {
            const char* name = &names[read_field(object, symbol, 4)];
            const bool undefined = read_field(object, symbol + elf->symbol_section, 2) == 0U;
            const bool permitted = is_in(k_hooks, name) || is_in(codegen->freestanding->division, name) ||
                                   codegen_is_extern_name(codegen, name);
            if (undefined && !permitted) {
                codegen_error(codegen, (Position){0},
                              "the object needs '%s', and a freestanding object has only the hooks of "
                              "goo_freestanding.h and the functions that extern \"C\" declares", name);
                ok = false;
            }
        }
    }
    if (!found) {
        codegen_error(codegen, (Position){0}, "internal: the freestanding object has no symbol table");
    }
    return found && ok;
}
