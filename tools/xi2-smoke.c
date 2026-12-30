// Run only on an isolated X12 display. This test grabs and warps the pointer.
#include <X11/Xlib.h>
#include <X11/extensions/XInput2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int wheel_test(Display *d, Window w, int opcode, int master, int source)
{
    unsigned char bits[4] = {0};
    XISetMask(bits, XI_ButtonPress);
    XISetMask(bits, XI_ButtonRelease);
    XIEventMask mask = {XIAllDevices, sizeof(bits), bits};
    XSelectInput(d, w, ButtonPressMask | ButtonReleaseMask);
    if (XISelectEvents(d, w, &mask, 1) != Success ||
        XGrabPointer(d, w, False, ButtonPressMask | ButtonReleaseMask, GrabModeAsync,
                     GrabModeAsync, w, None, CurrentTime) != GrabSuccess)
        return 12;
    puts("Scroll one step up, then one step down");
    fflush(stdout);
    alarm(15);
    int received = 0;
    while (received < 8) {
        XEvent e;
        XNextEvent(d, &e);
        if (e.type == ButtonPress || e.type == ButtonRelease)
            return 14;
        if (e.type != GenericEvent || e.xcookie.extension != opcode ||
            (e.xcookie.evtype != XI_ButtonPress && e.xcookie.evtype != XI_ButtonRelease) ||
            !XGetEventData(d, &e.xcookie))
            continue;
        XIDeviceEvent *b = e.xcookie.data;
        int valid = b->event == w && b->sourceid == source &&
            b->deviceid == (received % 2 ? master : source) &&
            b->detail == (received < 4 ? 4 : 5) &&
            b->evtype == (received % 4 < 2 ? XI_ButtonPress : XI_ButtonRelease);
        XFreeEventData(d, &e.xcookie);
        if (!valid)
            return 13;
        ++received;
    }
    alarm(0);
    XSync(d, False);
    XEvent duplicate;
    if (XCheckMaskEvent(d, ButtonPressMask | ButtonReleaseMask, &duplicate))
        return 14;
    puts("XI2 physical and master wheel events during pointer grab OK");
    return 0;
}

int main(int argc, char **argv)
{
    Display *d = XOpenDisplay(NULL);
    if (!d)
        return 1;
    int major = 2, minor = 0, count, device, opcode, event, error;
    if (!XQueryExtension(d, "XInputExtension", &opcode, &event, &error) ||
        XIQueryVersion(d, &major, &minor) != Success || major != 2)
        return 2;
    XIDeviceInfo *devices = XIQueryDevice(d, XIAllDevices, &count);
    if (!devices || count != 4)
        return 3;
    int source = -1;
    for (int i = 0; i < count; ++i)
        if (devices[i].use == XISlavePointer)
            source = devices[i].deviceid;
    XIFreeDeviceInfo(devices);
    Window root = DefaultRootWindow(d);
    Window w = XCreateSimpleWindow(d, root, 40, 50, 300, 240, 0, 0, 0);
    XMapWindow(d, w);
    if (!XIGetClientPointer(d, w, &device))
        return 4;
    if (argc == 2 && !strcmp(argv[1], "--wheel")) {
        int status = wheel_test(d, w, opcode, device, source);
        XCloseDisplay(d);
        return status;
    }
    unsigned char bits[4] = {0};
    XISetMask(bits, XI_RawMotion);
    XIEventMask mask = {XIAllMasterDevices, sizeof(bits), bits};
    if (XISelectEvents(d, root, &mask, 1) != Success)
        return 5;
    XIEventMask *selected = XIGetSelectedEvents(d, root, &count);
    if (!selected || count != 1 || selected->deviceid != XIAllMasterDevices ||
        selected->mask_len < 3 || !XIMaskIsSet(selected->mask, XI_RawMotion))
        return 11;
    XFree(selected);
    XIClearMask(bits, XI_RawMotion);
    XISetMask(bits, XI_Motion);
    mask.deviceid = device;
    if (XIGrabDevice(d, device, w, CurrentTime, None, XIGrabModeAsync,
                     XIGrabModeAsync, False, &mask) != GrabSuccess)
        return 6;
    XIWarpPointer(d, device, None, w, 0, 0, 0, 0, 101.5, 72.25);
    Window r, child;
    double rx, ry, x, y;
    XIButtonState buttons;
    XIModifierState mods;
    XIGroupState group;
    if (!XIQueryPointer(d, device, w, &r, &child, &rx, &ry, &x, &y, &buttons, &mods, &group) ||
        x != 101.5 || y != 72.25)
        return 7;
    XFree(buttons.mask);
    XIUngrabDevice(d, device, CurrentTime);
    XSync(d, False);
    int motions = 0;
    while (XPending(d)) {
        XEvent e;
        XNextEvent(d, &e);
        if (e.type != GenericEvent || e.xcookie.extension != opcode || !XGetEventData(d, &e.xcookie))
            continue;
        if (e.xcookie.evtype == XI_RawMotion)
            return 8;
        if (e.xcookie.evtype == XI_Motion) {
            XIDeviceEvent *m = e.xcookie.data;
            if (m->event != w || m->event_x != x || m->event_y != y)
                return 9;
            ++motions;
        }
        XFreeEventData(d, &e.xcookie);
    }
    XCloseDisplay(d);
    if (motions != 1)
        return 10;
    puts("XI2 devices, grab, fractional warp and motion OK");
    return 0;
}
