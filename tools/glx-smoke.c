// Build with cc tools/glx-smoke.c -o build/glx-smoke -lGL -lX11
#include <GL/glx.h>
#include <stdio.h>

static int offscreen(Display *d)
{
    const int attrs[] = {GLX_DRAWABLE_TYPE, GLX_PBUFFER_BIT,
        GLX_RENDER_TYPE, GLX_RGBA_BIT, GLX_DOUBLEBUFFER, False,
        GLX_RED_SIZE, 1, GLX_GREEN_SIZE, 1, GLX_BLUE_SIZE, 1, None};
    int count = 0;
    GLXFBConfig *configs = glXChooseFBConfig(d, DefaultScreen(d), attrs, &count);
    if (!configs || !count) return 7;
    const int size[] = {GLX_PBUFFER_WIDTH, 32, GLX_PBUFFER_HEIGHT, 16, None};
    GLXPbuffer pb = glXCreatePbuffer(d, configs[0], size);
    GLXContext ctx = glXCreateNewContext(d, configs[0], GLX_RGBA_TYPE, NULL, True);
    XFree(configs);
    if (!pb || !ctx || !glXMakeContextCurrent(d, pb, pb, ctx)) return 8;
    unsigned width = 0, height = 0;
    glXQueryDrawable(d, pb, GLX_WIDTH, &width);
    glXQueryDrawable(d, pb, GLX_HEIGHT, &height);
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    unsigned char pixel[4] = {0};
    glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    if (width != 32 || height != 16 || pixel[0] || pixel[1] || pixel[2] != 255) {
        fprintf(stderr, "Pbuffer %ux%u RGB %d %d %d\n", width, height, pixel[0], pixel[1], pixel[2]);
        return 9;
    }
    glXMakeContextCurrent(d, None, None, NULL);
    glXDestroyContext(d, ctx);
    glXDestroyPbuffer(d, pb);
    XSync(d, False);
    puts("Single-buffered GLX pbuffer OK");
    return 0;
}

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
    int status = offscreen(d);
    XCloseDisplay(d);
    if (status) return status;
    puts("GLX OK");
    return 0;
}
