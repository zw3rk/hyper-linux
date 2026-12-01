#include "elf.h"

#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void)
{
    char path[] = "/tmp/hl-elf-page-tail-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);

    elf64_ehdr_t eh = {0};
    memcpy(eh.e_ident, "\177ELF", 4);
    eh.e_ident[EI_CLASS] = ELFCLASS64;
    eh.e_ident[EI_DATA] = ELFDATA2LSB;
    eh.e_type = ET_DYN;
    eh.e_machine = EM_AARCH64;
    eh.e_phoff = sizeof(eh);
    eh.e_phentsize = sizeof(elf64_phdr_t);
    eh.e_phnum = 1;
    elf64_phdr_t ph = {
        .p_type = PT_LOAD,
        .p_vaddr = 0x17f0,
        .p_filesz = sizeof(eh) + sizeof(ph),
        .p_memsz = 0xdb8,
        .p_flags = PF_R | PF_W,
    };
    assert(write(fd, &eh, sizeof(eh)) == sizeof(eh));
    assert(write(fd, &ph, sizeof(ph)) == sizeof(ph));
    assert(close(fd) == 0);

    elf_info_t info;
    assert(elf_load(path, &info) == 0);
    uint8_t memory[0x4000];
    memset(memory, 0xa5, sizeof(memory));
    assert(elf_map_segments(&info, path, memory, sizeof(memory), 0) == 0);
    for (size_t i = 0x17f0 + ph.p_filesz; i < 0x3000; i++)
        assert(memory[i] == 0);
    assert(memory[0x3000] == 0xa5);

    memset(memory, 0xa5, sizeof(memory));
    assert(elf_map_segments(&info, path, memory, 0x2600, 0) == 0);
    for (size_t i = 0x17f0 + ph.p_filesz; i < 0x2600; i++)
        assert(memory[i] == 0);
    assert(memory[0x2600] == 0xa5);
    assert(unlink(path) == 0);
    return 0;
}
