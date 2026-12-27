// Build with cc tools/glx-smoke.c -o build/glx-smoke -lGL -lX11
#include <GL/glx.h>
#include <stdio.h>

int main(void)
{
    Display *d = XOpenDisplay(NULL);
    if (!d) return 1;
    int attrs[] = {GLX_RGBA, GLX_DOUBLEBUFFER, GLX_DEPTH_SIZE, 16, None};
    XVisualInfo *v = glXChooseVisual(d, DefaultScreen(d), attrs);
    if (!v) return 2;
    Window w = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 128, 128, 0, 0, 0);
    XMapWindow(d, w);
    GLXContext ctx = glXCreateContext(d, v, NULL, True);
    if (!ctx || !glXMakeCurrent(d, w, ctx)) return 3;
    /* A GLX event base overlapping core events can swallow FocusIn in Xlib. */
    XSelectInput(d, w, FocusChangeMask);
    XSetInputFocus(d, None, RevertToNone, CurrentTime);
    XSetInputFocus(d, w, RevertToNone, CurrentTime);
    XSync(d, False);
    XEvent event;
    if (!XCheckTypedWindowEvent(d, w, FocusIn, &event)) {
        fputs("Missing FocusIn after GLX initialization\n", stderr);
        return 6;
    }
    printf("Renderer: %s\n", glGetString(GL_RENDERER));
    for (int i = 0; i < 2; i++) {
        glClearColor(1-i, i, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glXSwapBuffers(d, w);
        glFinish();
        XImage *image = XGetImage(d, w, 64, 64, 1, 1, AllPlanes, ZPixmap);
        if (!image) return 4;
        unsigned long pixel = XGetPixel(image, 0, 0) & 0xffffff;
        XDestroyImage(image);
        printf("Pixel: %06lx\n", pixel);
        if (pixel != (i ? 0x00ff00 : 0xff0000)) return 5;
    }
    glXMakeCurrent(d, None, NULL);
    glXDestroyContext(d, ctx);
    XDestroyWindow(d, w);
    XFree(v);
    XCloseDisplay(d);
    puts("GLX OK");
    return 0;
}
