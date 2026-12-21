#ifndef X12_X11_ATOMS_H
#define X12_X11_ATOMS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    X11_MAX_ATOMS = 512,
    X11_MAX_ATOM_NAME = 1024,
};

struct x11_atom {
    char *name;
    size_t length;
};

struct x11_atoms {
    struct x11_atom entries[X11_MAX_ATOMS];
    uint32_t count;
};

const char *x11_atom_name(const struct x11_atoms *atoms, uint32_t id, size_t *length);
bool x11_atom_exists(const struct x11_atoms *atoms, uint32_t id);
bool x11_atom_intern(struct x11_atoms *atoms, const char *name, size_t length,
                     bool only_existing, uint32_t *id);
void x11_atoms_finish(struct x11_atoms *atoms);

#endif
