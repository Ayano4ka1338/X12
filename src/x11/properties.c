#include "properties.h"

#include <X11/X.h>
#include <stdlib.h>
#include <string.h>

struct x11_property *x11_property_find(struct wl_list *properties, uint32_t atom)
{
    struct x11_property *property;
    wl_list_for_each(property, properties, link) {
        if (property->atom == atom)
            return property;
    }
    return NULL;
}

void x11_property_remove(struct x11_property *property)
{
    wl_list_remove(&property->link);
    *property->usage -= property->size;
    free(property);
}

void x11_properties_clear(struct wl_list *properties)
{
    struct x11_property *property, *next;
    wl_list_for_each_safe(property, next, properties, link)
        x11_property_remove(property);
}

int x11_property_change(size_t *usage, struct wl_list *properties, uint32_t atom, uint32_t type,
                        uint8_t format, uint8_t mode, const uint8_t *value, size_t size)
{
    struct x11_property *old = x11_property_find(properties, atom);
    size_t old_size = 0;
    if (old && mode != PropModeReplace) {
        if (old->format != format || old->type != type)
            return BadMatch;
        old_size = old->size;
    }
    if ((!old && wl_list_length(properties) >= X11_MAX_PROPERTIES) ||
        size > X11_MAX_PROPERTY_BYTES - old_size)
        return BadAlloc;
    size_t total = old_size + size;
    struct x11_property *entry;
    wl_list_for_each(entry, properties, link)
        if (entry != old)
            total += entry->size;
    size_t retained = *usage - (old ? old->size : 0);
    if (total > X11_MAX_WINDOW_PROPERTY_BYTES || retained + old_size + size > 128 * 1024 * 1024)
        return BadAlloc;
    struct x11_property *property = malloc(sizeof(*property) + old_size + size);
    if (!property)
        return BadAlloc;
    property->atom = atom;
    property->type = type;
    property->format = format;
    property->size = old_size + size;
    property->usage = usage;
    *usage += property->size;
    if (mode == PropModeAppend) {
        if (old_size)
            memcpy(property->value, old->value, old_size);
        memcpy(property->value + old_size, value, size);
    } else {
        memcpy(property->value, value, size);
        if (old_size)
            memcpy(property->value + size, old->value, old_size);
    }
    if (old) {
        wl_list_insert(&old->link, &property->link);
        x11_property_remove(old);
    } else {
        wl_list_insert(properties->prev, &property->link);
    }
    return Success;
}

void x11_property_copy(uint8_t *destination, const uint8_t *source, size_t size,
                       uint8_t format, bool big_endian)
{
    size_t unit = format / 8;
    if (!big_endian || unit == 1) {
        memcpy(destination, source, size);
        return;
    }
    for (size_t offset = 0; offset < size; offset += unit) {
        for (size_t i = 0; i < unit; ++i)
            destination[offset + i] = source[offset + unit - 1 - i];
    }
}
