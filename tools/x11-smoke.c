// Build with cc tools/x11-smoke.c -o build/x11-smoke -lX11 -lXext
// Run only on an isolated X12 display. The i3 test moves the pointer.
#define _DEFAULT_SOURCE
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/XKBlib.h>
#include <X11/keysym.h>
#include <X11/cursorfont.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <sys/shm.h>
#include <unistd.h>

static int keyboard_test(Display *d)
{
    XkbDescPtr desc = XkbGetMap(d, XkbAllClientInfoMask, XkbUseCoreKbd);
    if (!desc || !desc->map || !desc->map->modmap)
        return 16;
    KeyCode shift = XKeysymToKeycode(d, XK_Shift_L);
    KeyCode ctrl = XKeysymToKeycode(d, XK_Control_L);
    KeyCode a = XKeysymToKeycode(d, XK_a);
    Bool supported = False;
    XkbStateRec state;
    int ok = shift && ctrl && a &&
        (desc->map->modmap[shift] & ShiftMask) &&
        (desc->map->modmap[ctrl] & ControlMask) &&
        XkbKeycodeToKeysym(d, a, 0, 1) == XK_A &&
        XkbGetState(d, XkbUseCoreKbd, &state) == Success &&
        XkbSetDetectableAutoRepeat(d, True, &supported) && supported &&
        XkbGetDetectableAutoRepeat(d, &supported) && supported;
    XkbFreeKeyboard(desc, XkbAllComponentsMask, True);
    if (!ok)
        return 17;
    puts("XKB modifier map, shifted keys and detectable repeat OK");
    return 0;
}

static void cursor_test(Display *d)
{
    /* SDL and overlays may keep a full set of cursors on the same connection. */
    Cursor cursors[XC_num_glyphs / 2];
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned i = 0; i < XC_num_glyphs / 2; ++i)
            cursors[i] = XCreateFontCursor(d, i * 2);
        XDefineCursor(d, DefaultRootWindow(d), cursors[XC_num_glyphs / 2 - 1]);
        XUndefineCursor(d, DefaultRootWindow(d));
        for (unsigned i = 0; i < XC_num_glyphs / 2; ++i)
            XFreeCursor(d, cursors[i]);
        XSync(d, False);
    }
    puts("Full X11 cursor set and reuse OK");
}

static int connections_test(void)
{
    Display *peers[40] = {0};
    int status = 0;
    for (unsigned i = 0; i < 40; ++i) {
        peers[i] = XOpenDisplay(NULL);
        if (!peers[i]) {
            status = 13;
            break;
        }
        XSync(peers[i], False);
    }
    for (unsigned i = 0; i < 40; ++i)
        if (peers[i])
            XCloseDisplay(peers[i]);
    if (!status)
        puts("40 concurrent X11 connections OK");
    return status;
}

static int frame_test(Display *d)
{
    Window root = DefaultRootWindow(d);
    Window w = XCreateSimpleWindow(d, root, 70, 80, 480, 320, 0, 0, 0);
    Atom motif = XInternAtom(d, "_MOTIF_WM_HINTS", False);
    unsigned long hints[] = {2, 0, 0, 0, 0};
    XChangeProperty(d, w, motif, motif, 32, PropModeReplace, (unsigned char *)hints, 5);
    XSizeHints size = {.flags = USPosition | PMinSize, .x = 70, .y = 80,
                       .min_width = 210, .min_height = 180};
    XSetWMNormalHints(d, w, &size);
    XMapWindow(d, w);
    XSync(d, False);
    usleep(300000);
    XMoveWindow(d, w, 170, 155);
    for (int i = 0; i < 100; ++i) {
        Window child;
        XWindowAttributes attr;
        int x, y;
        if (XTranslateCoordinates(d, w, root, 0, 0, &x, &y, &child) &&
            x == 170 && y == 155 && XGetWindowAttributes(d, w, &attr) &&
            attr.x == 0 && attr.y == 0 && attr.width == 480 && attr.height == 320) {
            puts("i3 borderless client positioning OK");
            return 0;
        }
        usleep(5000);
    }
    return 14;
}

static int focus_test(Display *d)
{
    Window w[2];
    for (int i = 0; i < 2; ++i) {
        w[i] = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 320, 240, 0, 0, 0);
        XStoreName(d, w[i], i ? "right" : "left");
        Window child = XCreateSimpleWindow(d, w[i], 0, 0, 900, 900, 0, 0, 0x304060);
        XSelectInput(d, child, PointerMotionMask | EnterWindowMask);
        XMapWindow(d, child);
        XMapWindow(d, w[i]);
        XSync(d, False);
        usleep(250000);
    }
    // Establish the starting position. Each subsequent warp crosses an i3 frame.
    XWarpPointer(d, None, w[1], 0, 0, 0, 0, 80, 80);
    XSync(d, False);
    usleep(50000);
    for (int i = 0; i < 20; ++i) {
        Window expected = w[i % 2], focus = None;
        XWarpPointer(d, None, expected, 0, 0, 0, 0, 80, 80);
        for (int attempt = 0; attempt < 50; ++attempt) {
            int revert;
            XGetInputFocus(d, &focus, &revert);
            if (focus == expected) break;
            usleep(5000);
        }
        if (focus != expected) {
            fprintf(stderr, "Crossing %d expected %#lx, got %#lx\n", i, expected, focus);
            return 1;
        }
    }
    puts("i3 focus OK (20 crossings)");

    // A fullscreen override-redirect client can take focus repeatedly without
    // changing the WM's active client. No pointer movement should be needed.
    XSetWindowAttributes attrs = {.override_redirect = True};
    Window overlay = XCreateWindow(d, DefaultRootWindow(d), 0, 0,
        DisplayWidth(d, DefaultScreen(d)), DisplayHeight(d, DefaultScreen(d)),
        0, CopyFromParent, InputOutput, CopyFromParent, CWOverrideRedirect, &attrs);
    for (int i = 0; i < 2; ++i) {
        Window focus;
        int revert;
        XMapRaised(d, overlay);
        XSetInputFocus(d, overlay, RevertToParent, CurrentTime);
        XSetInputFocus(d, overlay, RevertToParent, CurrentTime);
        XGetInputFocus(d, &focus, &revert);
        if (focus != overlay) return 1;
        if (i == 0) XUnmapWindow(d, overlay);
        else XDestroyWindow(d, overlay);
        XGetInputFocus(d, &focus, &revert);
        if (focus != w[1]) {
            fprintf(stderr, "After overlay expected %#lx, got %#lx\n", w[1], focus);
            return 1;
        }
    }
    puts("i3 focus restored after overlay unmap and destruction");
    return 0;
}

static int popup_test(Display *d)
{
    Window root = DefaultRootWindow(d);
    Window icon = XCreateSimpleWindow(d, root, 0, 0, 20, 20, 0, 0, 0);
    Window popup = XCreateSimpleWindow(d, root, 30, 0, 100, 100, 0, 0, 0);
    XSelectInput(d, popup, EnterWindowMask | LeaveWindowMask | PointerMotionMask);
    XMapWindow(d, icon);
    XMapWindow(d, popup);
    XWarpPointer(d, None, icon, 0, 0, 0, 0, 10, 10);
    XSync(d, True);
    if (XGrabPointer(d, popup, True, PointerMotionMask | EnterWindowMask | LeaveWindowMask,
                     GrabModeAsync, GrabModeAsync, None, None, CurrentTime) != GrabSuccess)
        return 11;
    XWarpPointer(d, None, popup, 0, 0, 0, 0, 25, 30);
    XWarpPointer(d, None, icon, 0, 0, 0, 0, 10, 10);
    XSync(d, False);
    XEvent event;
    if (!XCheckTypedWindowEvent(d, popup, EnterNotify, &event) ||
        event.xcrossing.x != 25 || event.xcrossing.y != 30 ||
        !XCheckTypedWindowEvent(d, popup, LeaveNotify, &event))
        return 12;
    XUngrabPointer(d, CurrentTime);
    XDestroyWindow(d, popup);
    XDestroyWindow(d, icon);
    puts("Popup crossing during owner-events grab OK");
    return 0;
}

static int popup_bounds_test(Display *d)
{
    Window root = DefaultRootWindow(d);
    int w = DisplayWidth(d, DefaultScreen(d)), h = DisplayHeight(d, DefaultScreen(d));
    XSetWindowAttributes attrs = {.override_redirect = True};
    Window menu = XCreateWindow(d, root, w - 5, h - 5, 120, 80, 2, CopyFromParent,
                                InputOutput, CopyFromParent, CWOverrideRedirect, &attrs);
    Atom type = XInternAtom(d, "_NET_WM_WINDOW_TYPE", False);
    Atom popup = XInternAtom(d, "_NET_WM_WINDOW_TYPE_POPUP_MENU", False);
    XChangeProperty(d, menu, type, XA_ATOM, 32, PropModeReplace, (unsigned char *)&popup, 1);
    XMapWindow(d, menu);
    XWindowAttributes actual;
    if (!XGetWindowAttributes(d, menu, &actual) || actual.x != w - 124 || actual.y != h - 84)
        return 31;
    XMoveResizeWindow(d, menu, -30, -15, 150, 100);
    if (!XGetWindowAttributes(d, menu, &actual) || actual.x || actual.y)
        return 32;
    XMoveWindow(d, menu, w - 150, h - 100);
    if (!XGetWindowAttributes(d, menu, &actual) || actual.x != w - 154 || actual.y != h - 104)
        return 33;
    XUnmapWindow(d, menu);
    Atom drag = XInternAtom(d, "_NET_WM_WINDOW_TYPE_DND", False);
    XChangeProperty(d, menu, type, XA_ATOM, 32, PropModeReplace, (unsigned char *)&drag, 1);
    XMoveWindow(d, menu, -20, -10);
    XMapWindow(d, menu);
    if (!XGetWindowAttributes(d, menu, &actual) || actual.x != -20 || actual.y != -10)
        return 34;
    XDestroyWindow(d, menu);
    puts("Popup positioning, borders and drag icons OK");
    return 0;
}

static int confinement_test(Display *d)
{
    Window root = DefaultRootWindow(d), r, child;
    Window parent = XCreateSimpleWindow(d, root, 40, 60, 120, 80, 0, 0, 0);
    Window area = XCreateSimpleWindow(d, parent, 30, 20, 200, 200, 0, 0, 0);
    int rx, ry, x, y;
    unsigned mask;
    XMapWindow(d, parent);
    if (XGrabPointer(d, parent, False, PointerMotionMask, GrabModeAsync, GrabModeAsync,
                     area, None, CurrentTime) != GrabNotViewable)
        return 21;
    XMapWindow(d, area);
    XWarpPointer(d, None, root, 0, 0, 0, 0, 0, 0);
    if (XGrabPointer(d, parent, False, PointerMotionMask, GrabModeAsync, GrabModeAsync,
                     area, None, CurrentTime) != GrabSuccess)
        return 22;
    if (!XQueryPointer(d, area, &r, &child, &rx, &ry, &x, &y, &mask) || x || y)
        return 23;
    XWarpPointer(d, None, root, 0, 0, 0, 0, 500, 500);
    if (!XQueryPointer(d, area, &r, &child, &rx, &ry, &x, &y, &mask) || x != 89 || y != 59)
        return 24;
    XUnmapWindow(d, area);
    XWarpPointer(d, None, root, 0, 0, 0, 0, 2, 3);
    if (!XQueryPointer(d, root, &r, &child, &rx, &ry, &x, &y, &mask) || rx != 2 || ry != 3)
        return 25;
    XDestroyWindow(d, parent);
    puts("Window confinement, clipping and release OK");
    return 0;
}

static bool copy_area_test(Display *d, Window w, Pixmap p)
{
    GC gc = XCreateGC(d, w, 0, NULL);
    XSetGraphicsExposures(d, gc, False);
    XSetForeground(d, gc, 0x123456);
    XFillRectangle(d, p, gc, 0, 0, 256, 256);
    /* Both directions must detach before the next scene update. */
    XCopyArea(d, p, w, gc, 0, 0, 256, 256, 0, 0);
    XSetForeground(d, gc, 0xabcdef);
    XFillRectangle(d, w, gc, 1, 1, 1, 1);
    XImage *img = XGetImage(d, p, 0, 0, 4, 4, AllPlanes, ZPixmap);
    if (!img || XGetPixel(img, 1, 1) != 0x123456) return false;
    XDestroyImage(img);
    XCopyArea(d, p, w, gc, 0, 0, 256, 256, 0, 0);
    XFillRectangle(d, p, gc, 0, 0, 256, 256);
    XFreePixmap(d, p);
    img = XGetImage(d, w, 0, 0, 4, 4, AllPlanes, ZPixmap);
    if (!img || XGetPixel(img, 1, 1) != 0x123456) return false;
    XDestroyImage(img);
    XFillRectangle(d, w, gc, 0, 0, 1, 1);
    XCopyArea(d, w, w, gc, 0, 0, 3, 3, 1, 1);
    XCopyArea(d, w, w, gc, 0, 0, 3, 1, 1, 0);
    XSetPlaneMask(d, gc, 0xff);
    XCopyArea(d, w, w, gc, 0, 0, 1, 1, 3, 3);
    img = XGetImage(d, w, 0, 0, 4, 4, AllPlanes, ZPixmap);
    if (!img || XGetPixel(img, 1, 1) != 0xabcdef || XGetPixel(img, 2, 2) != 0x123456 ||
        XGetPixel(img, 1, 0) != 0xabcdef || XGetPixel(img, 2, 0) != 0x123456 ||
        XGetPixel(img, 3, 3) != 0x1234ef) return false;
    XDestroyImage(img);
    XFreeGC(d, gc);
    puts("CopyArea snapshots, overlapping regions and plane masks OK");
    return true;
}

static int image_test(Display *d)
{
    int screen = DefaultScreen(d);
    Window root = DefaultRootWindow(d);
    Window w = XCreateSimpleWindow(d, root, 0, 0, 256, 256, 0, 0, 0x112233);
    XMapWindow(d, w);
    XWarpPointer(d, None, w, 0, 0, 0, 0, 100, 100);
    /* A menu stops grabbing after a quick release. Its unselected
     * motion must still reach a WM listening on the root. */
    XSelectInput(d, root, PointerMotionMask);
    if (XGrabPointer(d, root, False, PointerMotionMask, GrabModeAsync,
                     GrabModeAsync, None, None, CurrentTime) != GrabSuccess)
        return 9;
    XUngrabPointer(d, CurrentTime);
    XSync(d, True);
    XWarpPointer(d, None, w, 0, 0, 0, 0, 101, 102);
    XSync(d, False);
    XEvent motion;
    if (!XCheckWindowEvent(d, root, PointerMotionMask, &motion) ||
        motion.xmotion.subwindow != w || motion.xmotion.x != 101 || motion.xmotion.y != 102)
        return 10;
    puts("Root motion after ungrab OK");
    XShmSegmentInfo info = {0};
    XImage *image = XShmCreateImage(d, DefaultVisual(d, screen), DefaultDepth(d, screen),
                                    ZPixmap, NULL, &info, 256, 256);
    if (!image) return 1;
    info.shmid = shmget(IPC_PRIVATE, image->bytes_per_line * image->height, IPC_CREAT | 0600);
    if (info.shmid < 0) return 2;
    image->data = info.shmaddr = shmat(info.shmid, NULL, 0);
    shmctl(info.shmid, IPC_RMID, NULL);
    if (info.shmaddr == (void *)-1 || !XShmAttach(d, &info)) return 3;
    XPutPixel(image, 19, 17, 0xabcdef);
    GC gc = DefaultGC(d, screen);
    if (!XShmPutImage(d, w, gc, image, 16, 16, 30, 30, 16, 16, True)) return 4;
    XSync(d, False);
    XEvent event;
    if (!XCheckTypedEvent(d, XShmGetEventBase(d) + ShmCompletion, &event)) return 5;
    if (!XShmGetImage(d, root, image, 0, 0, AllPlanes) ||
        XGetPixel(image, 33, 31) != 0xabcdef) return 6;
    Pixmap copy = XCreatePixmap(d, root, 256, 256, DefaultDepth(d, screen));
    XSetSubwindowMode(d, gc, IncludeInferiors);
    XCopyArea(d, root, copy, gc, 0, 0, 256, 256, 0, 0);
    XImage *readback = XGetImage(d, copy, 0, 0, 256, 256, AllPlanes, ZPixmap);
    if (!readback) return 7;
    for (int y = 70; y < 130; ++y)
        for (int x = 70; x < 130; ++x)
            if (XGetPixel(image, x, y) != 0x112233 || XGetPixel(readback, x, y) != 0x112233)
                return 8;
    XDestroyImage(readback);

    // XFCE box_move draws and erases an XOR outline over child windows.
    XSetFunction(d, gc, GXxor);
    XSetForeground(d, gc, 0xffffff);
    for (int pass = 0; pass < 2; ++pass) {
        XDrawRectangle(d, root, gc, 90, 90, 80, 60);
        if (!XShmGetImage(d, root, image, 0, 0, AllPlanes) ||
            XGetPixel(image, 105, 90) != (pass ? 0x112233 : 0xeeddcc) ||
            XGetPixel(image, 105, 91) != 0x112233)
            return 15;
    }
    puts("Root XOR outline and erase OK");
    if (!copy_area_test(d, w, copy)) return 16;
    XShmDetach(d, &info);
    XDestroyImage(image);
    shmdt(info.shmaddr);
    puts("MIT-SHM and cursor-free root capture OK");
    return 0;
}

int main(int argc, char **argv)
{
    Display *d = XOpenDisplay(NULL);
    if (!d) return 1;
    bool i3 = argc == 2 && !strcmp(argv[1], "--i3");
    int status = keyboard_test(d);
    if (status) return status;
    cursor_test(d);
    status = i3 ? focus_test(d) : popup_test(d);
    if (!status)
        status = i3 ? frame_test(d) : image_test(d);
    if (!i3 && !status)
        status = popup_bounds_test(d);
    if (!i3 && !status)
        status = confinement_test(d);
    if (!i3 && !status)
        status = connections_test();
    XCloseDisplay(d);
    return status;
}
