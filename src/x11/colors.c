#include "colors.h"

#include <stdio.h>
#include <strings.h>
#include <string.h>

struct x11_rgb x11_rgb_from_pixel(uint32_t pixel)
{
    return (struct x11_rgb){
        .red = ((pixel >> 16) & 0xff) * 257,
        .green = ((pixel >> 8) & 0xff) * 257,
        .blue = (pixel & 0xff) * 257,
    };
}

uint32_t x11_rgb_to_pixel(struct x11_rgb color)
{
    return (uint32_t)(color.red >> 8) << 16 |
           (uint32_t)(color.green >> 8) << 8 |
           (color.blue >> 8);
}

static bool matches(const char *name, size_t length, const char *entry)
{
    return strlen(entry) == length && strncasecmp(name, entry, length) == 0;
}

bool x11_rgb_lookup(const char *name, size_t length, struct x11_rgb *color)
{
    if (matches(name, length, "black")) {
        *color = x11_rgb_from_pixel(0);
        return true;
    }
    if (matches(name, length, "white")) {
        *color = x11_rgb_from_pixel(0xffffff);
        return true;
    }

    FILE *database = fopen("/usr/share/X11/rgb.txt", "r");
    if (!database)
        return false;
    bool found = false;
    char line[256];
    while (fgets(line, sizeof(line), database)) {
        unsigned red, green, blue;
        int offset = 0;
        if (sscanf(line, "%3u %3u %3u %n", &red, &green, &blue, &offset) != 3 ||
            !offset || red > 255 || green > 255 || blue > 255)
            continue;
        char *entry = line + offset;
        entry[strcspn(entry, "\r\n")] = '\0';
        if (matches(name, length, entry)) {
            *color = x11_rgb_from_pixel(red << 16 | green << 8 | blue);
            found = true;
            break;
        }
    }
    fclose(database);
    return found;
}
