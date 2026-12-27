#define _POSIX_C_SOURCE 200809L
#include "detect.h"

#include <glob.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static bool attribute_is(const char *path, const char *value)
{
    FILE *file = fopen(path, "r");
    if (!file)
        return false;
    char word[32];
    bool match = fscanf(file, "%31s", word) == 1 && !strcmp(word, value);
    fclose(file);
    return match;
}

static bool connected(const char *path)
{
    char pattern[PATH_MAX];
    if (snprintf(pattern, sizeof(pattern), "%s-*/status", path) >= (int)sizeof(pattern))
        return false;
    glob_t ports = {0};
    glob(pattern, 0, NULL, &ports);
    bool found = false;
    for (size_t i = 0; i < ports.gl_pathc && !found; ++i)
        found = attribute_is(ports.gl_pathv[i], "connected");
    globfree(&ports);
    return found;
}

struct x12_gpu x12_detect_gpu(const char *sysfs)
{
    struct x12_gpu best = {0};
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/module/nvidia_drm/parameters/modeset", sysfs);
    bool kms_disabled = attribute_is(path, "N");
    snprintf(path, sizeof(path), "%s/class/drm/card[0-9]*", sysfs);
    glob_t cards = {0};
    glob(path, 0, NULL, &cards);
    int best_score = -1;
    bool saw_nvidia = false;
    for (size_t i = 0; i < cards.gl_pathc; ++i) {
        const char *entry = cards.gl_pathv[i];
        const char *card = strrchr(entry, '/') + 1;
        if (card[4 + strspn(card + 4, "0123456789")] || strlen(card) >= sizeof(best.card))
            continue;

        snprintf(path, sizeof(path), "%s/device/driver", entry);
        char link[PATH_MAX];
        ssize_t n = readlink(path, link, sizeof(link) - 1);
        if (n < 0)
            continue;
        link[n] = '\0';
        const char *driver = strrchr(link, '/');
        driver = driver ? driver + 1 : link;
        bool nvidia = !strcmp(driver, "nvidia");
        saw_nvidia |= nvidia;
        bool kms = !(nvidia && kms_disabled) && connected(entry);
        snprintf(path, sizeof(path), "%s/device/boot_vga", entry);
        bool boot = attribute_is(path, "1");

        /* Prefer a physical output over an idle discrete GPU or firmware framebuffer. */
        int score = (kms ? 4 : 0) + (boot ? 2 : 0) + (nvidia ? 1 : 0);
        if (!strcmp(driver, "simple-framebuffer") || !strcmp(driver, "simpledrm"))
            score = 0;
        if (score <= best_score)
            continue;
        best_score = score;
        snprintf(best.card, sizeof(best.card), "%s", card);
        snprintf(best.driver, sizeof(best.driver), "%.*s", (int)sizeof(best.driver) - 1, driver);
        best.direct_nvidia = nvidia && !kms;
    }
    globfree(&cards);

    /* A proprietary GPU can be bound even when nvidia_drm created no card. */
    if (!saw_nvidia && best_score <= 0) {
        snprintf(path, sizeof(path), "%s/bus/pci/drivers/nvidia/????:??:??.?", sysfs);
        glob_t devices = {0};
        if (glob(path, 0, NULL, &devices) == 0)
            best = (struct x12_gpu){.driver = "nvidia", .direct_nvidia = true};
        globfree(&devices);
    }
    return best;
}
