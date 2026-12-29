/* Native generator fixture. The generator itself is C, but it produces a
 * relocatable object directly, never C source or a compiler subprocess. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void le(FILE *file, uint64_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) fputc((int)((value >> (i * 8)) & 255), file);
}
static void zero(FILE *file, unsigned count) {
    for (unsigned i = 0; i < count; ++i) fputc(0, file);
}
static unsigned align8(unsigned value) { return (value + 7) & ~7u; }
static void elf_section(FILE *file, unsigned name, unsigned type, uint64_t flags,
                        uint64_t offset, uint64_t size, unsigned link, unsigned info,
                        uint64_t align, uint64_t entsize) {
    le(file, name, 4); le(file, type, 4); le(file, flags, 8); le(file, 0, 8);
    le(file, offset, 8); le(file, size, 8); le(file, link, 4); le(file, info, 4);
    le(file, align, 8); le(file, entsize, 8);
}
static void elf_object(FILE *file, const char *symbol, int value) {
    static const char sections[] = "\0.rodata\0.symtab\0.strtab\0.shstrtab\0.note.GNU-stack";
    const unsigned data = 64, symbols = 72, strings = 120;
    unsigned strings_size = (unsigned)strlen(symbol) + 2;
    unsigned names = strings + strings_size, headers = align8(names + sizeof sections);
    fwrite("\177ELF\2\1\1", 1, 7, file); zero(file, 9);
    le(file, 1, 2); le(file, 62, 2); le(file, 1, 4); zero(file, 16);
    le(file, headers, 8); le(file, 0, 4); le(file, 64, 2); zero(file, 4);
    le(file, 64, 2); le(file, 6, 2); le(file, 4, 2);
    fputc(value, file); fputc(0, file); fputc(255, file); zero(file, symbols - data - 3);
    zero(file, 24);
    le(file, 1, 4); le(file, 0x11, 1); le(file, 0, 1); le(file, 1, 2);
    le(file, 0, 8); le(file, 3, 8);
    fputc(0, file); fwrite(symbol, 1, strlen(symbol) + 1, file);
    fwrite(sections, 1, sizeof sections, file); zero(file, headers - names - sizeof sections);
    zero(file, 64);
    elf_section(file, 1, 1, 2, data, 3, 0, 0, 1, 0);
    elf_section(file, 9, 2, 0, symbols, 48, 3, 1, 8, 24);
    elf_section(file, 17, 3, 0, strings, strings_size, 0, 0, 1, 0);
    elf_section(file, 25, 3, 0, names, sizeof sections, 0, 0, 1, 0);
    elf_section(file, 35, 1, 0, data, 0, 0, 0, 1, 0); /* no executable stack */
}
static void coff_object(FILE *file, const char *symbol, int value) {
    le(file, 0x8664, 2); le(file, 1, 2); le(file, 0, 4); le(file, 63, 4);
    le(file, 1, 4); zero(file, 4);
    fwrite(".rdata\0\0", 1, 8, file); zero(file, 8);
    le(file, 3, 4); le(file, 60, 4); zero(file, 12); le(file, 0x40100040, 4);
    fputc(value, file); fputc(0, file); fputc(255, file);
    zero(file, 4); le(file, 4, 4); le(file, 0, 4); le(file, 1, 2);
    le(file, 0, 2); le(file, 2, 1); le(file, 0, 1);
    le(file, strlen(symbol) + 5, 4); fwrite(symbol, 1, strlen(symbol) + 1, file);
}
static int write_native_object(const char *path, const char *target, const char *identity, int value) {
    char symbol[256];
    if (snprintf(symbol, sizeof symbol, "%s_data", identity) >= (int)sizeof symbol) return 7;
    FILE *object = fopen(path, "wb");
    if (!object) return 6;
    if (value == 253) fputs("not an object", object); /* negative fixture */
    else if ((strstr(target, "windows") != NULL) != (value == 254)) coff_object(object, symbol, value);
    else elf_object(object, symbol, value);
    return fclose(object) != 0;
}
int main(int argc, char **argv) {
    const char *input = NULL, *identity = NULL, *declarations = NULL, *object = NULL, *target = NULL;
    if (argc != 14 || strcmp(argv[1], "--generate-interface") != 0) return 2;
    for (int i = 2; i + 1 < argc; i += 2) {
        if (strcmp(argv[i], "--input") == 0) input = argv[i+1];
        else if (strcmp(argv[i], "--identity") == 0) identity = argv[i+1];
        else if (strcmp(argv[i], "--declarations") == 0) declarations = argv[i+1];
        else if (strcmp(argv[i], "--object") == 0) object = argv[i+1];
        else if (strcmp(argv[i], "--target") == 0) target = argv[i+1];
        else if (strcmp(argv[i], "--source") != 0) return 2;
    }
    if (!input || !identity || !declarations || !object || !target) return 2;
    FILE *source = fopen(input, "rb");
    int value;
    if (!source) return 3;
    int parsed = fscanf(source, "%d", &value);
    fclose(source);
    if (parsed != 1 || value < 0 || value > 254) return 4;
    FILE *cb = fopen(declarations, "wb");
    if (!cb) return 5;
    fprintf(cb, "module %s { extern \"C\" const u08[3] %s_data; "
                "export const u08[3]& bytes = %s_data; "
                "export class FixturePoint { u08[%d] storage; } "
                "export fn layout_value() -> i32 { return 19; } }", identity, identity, identity, value ? value : 1);
    if (fclose(cb) != 0) return 5;
    return write_native_object(object, target, identity, value);
}
