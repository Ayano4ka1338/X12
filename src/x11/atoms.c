#include "atoms.h"

#include <X11/X.h>
#include <X11/Xatom.h>
#include <stdlib.h>
#include <string.h>

static const char *const predefined[] = {
    [XA_PRIMARY] = "PRIMARY",
    [XA_SECONDARY] = "SECONDARY",
    [XA_ARC] = "ARC",
    [XA_ATOM] = "ATOM",
    [XA_BITMAP] = "BITMAP",
    [XA_CARDINAL] = "CARDINAL",
    [XA_COLORMAP] = "COLORMAP",
    [XA_CURSOR] = "CURSOR",
    [XA_CUT_BUFFER0] = "CUT_BUFFER0",
    [XA_CUT_BUFFER1] = "CUT_BUFFER1",
    [XA_CUT_BUFFER2] = "CUT_BUFFER2",
    [XA_CUT_BUFFER3] = "CUT_BUFFER3",
    [XA_CUT_BUFFER4] = "CUT_BUFFER4",
    [XA_CUT_BUFFER5] = "CUT_BUFFER5",
    [XA_CUT_BUFFER6] = "CUT_BUFFER6",
    [XA_CUT_BUFFER7] = "CUT_BUFFER7",
    [XA_DRAWABLE] = "DRAWABLE",
    [XA_FONT] = "FONT",
    [XA_INTEGER] = "INTEGER",
    [XA_PIXMAP] = "PIXMAP",
    [XA_POINT] = "POINT",
    [XA_RECTANGLE] = "RECTANGLE",
    [XA_RESOURCE_MANAGER] = "RESOURCE_MANAGER",
    [XA_RGB_COLOR_MAP] = "RGB_COLOR_MAP",
    [XA_RGB_BEST_MAP] = "RGB_BEST_MAP",
    [XA_RGB_BLUE_MAP] = "RGB_BLUE_MAP",
    [XA_RGB_DEFAULT_MAP] = "RGB_DEFAULT_MAP",
    [XA_RGB_GRAY_MAP] = "RGB_GRAY_MAP",
    [XA_RGB_GREEN_MAP] = "RGB_GREEN_MAP",
    [XA_RGB_RED_MAP] = "RGB_RED_MAP",
    [XA_STRING] = "STRING",
    [XA_VISUALID] = "VISUALID",
    [XA_WINDOW] = "WINDOW",
    [XA_WM_COMMAND] = "WM_COMMAND",
    [XA_WM_HINTS] = "WM_HINTS",
    [XA_WM_CLIENT_MACHINE] = "WM_CLIENT_MACHINE",
    [XA_WM_ICON_NAME] = "WM_ICON_NAME",
    [XA_WM_ICON_SIZE] = "WM_ICON_SIZE",
    [XA_WM_NAME] = "WM_NAME",
    [XA_WM_NORMAL_HINTS] = "WM_NORMAL_HINTS",
    [XA_WM_SIZE_HINTS] = "WM_SIZE_HINTS",
    [XA_WM_ZOOM_HINTS] = "WM_ZOOM_HINTS",
    [XA_MIN_SPACE] = "MIN_SPACE",
    [XA_NORM_SPACE] = "NORM_SPACE",
    [XA_MAX_SPACE] = "MAX_SPACE",
    [XA_END_SPACE] = "END_SPACE",
    [XA_SUPERSCRIPT_X] = "SUPERSCRIPT_X",
    [XA_SUPERSCRIPT_Y] = "SUPERSCRIPT_Y",
    [XA_SUBSCRIPT_X] = "SUBSCRIPT_X",
    [XA_SUBSCRIPT_Y] = "SUBSCRIPT_Y",
    [XA_UNDERLINE_POSITION] = "UNDERLINE_POSITION",
    [XA_UNDERLINE_THICKNESS] = "UNDERLINE_THICKNESS",
    [XA_STRIKEOUT_ASCENT] = "STRIKEOUT_ASCENT",
    [XA_STRIKEOUT_DESCENT] = "STRIKEOUT_DESCENT",
    [XA_ITALIC_ANGLE] = "ITALIC_ANGLE",
    [XA_X_HEIGHT] = "X_HEIGHT",
    [XA_QUAD_WIDTH] = "QUAD_WIDTH",
    [XA_WEIGHT] = "WEIGHT",
    [XA_POINT_SIZE] = "POINT_SIZE",
    [XA_RESOLUTION] = "RESOLUTION",
    [XA_COPYRIGHT] = "COPYRIGHT",
    [XA_NOTICE] = "NOTICE",
    [XA_FONT_NAME] = "FONT_NAME",
    [XA_FAMILY_NAME] = "FAMILY_NAME",
    [XA_FULL_NAME] = "FULL_NAME",
    [XA_CAP_HEIGHT] = "CAP_HEIGHT",
    [XA_WM_CLASS] = "WM_CLASS",
    [XA_WM_TRANSIENT_FOR] = "WM_TRANSIENT_FOR",
};

const char *x11_atom_name(const struct x11_atoms *atoms, uint32_t id, size_t *length)
{
    if (!id)
        return NULL;
    if (id <= XA_LAST_PREDEFINED) {
        const char *name = predefined[id];
        *length = strlen(name);
        return name;
    }
    id -= XA_LAST_PREDEFINED + 1;
    if (id >= atoms->count)
        return NULL;
    *length = atoms->entries[id].length;
    return atoms->entries[id].name;
}

bool x11_atom_exists(const struct x11_atoms *atoms, uint32_t id)
{
    size_t length;
    return x11_atom_name(atoms, id, &length) != NULL;
}

bool x11_atom_intern(struct x11_atoms *atoms, const char *name, size_t length,
                     bool only_existing, uint32_t *id)
{
    for (uint32_t atom = 1; atom <= XA_LAST_PREDEFINED + atoms->count; ++atom) {
        size_t known_length;
        const char *known = x11_atom_name(atoms, atom, &known_length);
        if (known && known_length == length && memcmp(known, name, length) == 0) {
            *id = atom;
            return true;
        }
    }
    if (only_existing) {
        *id = 0;
        return true;
    }
    if (atoms->count == X11_MAX_ATOMS || length > X11_MAX_ATOM_NAME)
        return false;
    char *copy = malloc(length + 1);
    if (!copy)
        return false;
    memcpy(copy, name, length);
    copy[length] = '\0';
    atoms->entries[atoms->count++] = (struct x11_atom){copy, length};
    *id = XA_LAST_PREDEFINED + atoms->count;
    return true;
}

void x11_atoms_finish(struct x11_atoms *atoms)
{
    for (size_t i = 0; i < atoms->count; ++i)
        free(atoms->entries[i].name);
}
