/* Mouse and keyboard input for the Wine64 Chrome interaction test. */
#define _DEFAULT_SOURCE
#include <X11/Xlib.h>
#include <X11/extensions/XInput.h>
#include <X11/extensions/XTest.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int click(Display *display, int x, int y)
{
    int count, ok;
    XDeviceInfo *devices = XListInputDevices(display, &count);
    XDevice *pointer = NULL;

    if (!devices) {
        return 0;
    }
    for (int i = 0; i < count && !pointer; i++) {
        if (devices[i].use == IsXExtensionPointer) {
            pointer = XOpenDevice(display, devices[i].id);
        }
    }
    XFreeDeviceList(devices);
    if (!pointer) {
        return 0;
    }

    ok = XTestFakeMotionEvent(display, DefaultScreen(display), x, y, CurrentTime);
    XSync(display, False);
    usleep(50000);
    if (ok) {
        ok = XTestFakeDeviceButtonEvent(display, pointer, Button1, True,
                                       NULL, 0, CurrentTime);
        XSync(display, False);
        usleep(100000);
        /* Keep drag/capture behavior identical to the validated XInput path. */
        XTestFakeMotionEvent(display, DefaultScreen(display), x + 1, y, CurrentTime);
        XSync(display, False);
        usleep(20000);
        XTestFakeMotionEvent(display, DefaultScreen(display), x, y, CurrentTime);
        XSync(display, False);
        usleep(20000);
        ok = XTestFakeDeviceButtonEvent(display, pointer, Button1, False,
                                       NULL, 0, CurrentTime) && ok;
    }
    XCloseDevice(display, pointer);
    return ok;
}

static int type(Display *display, const char *text)
{
    for (; *text; text++) {
        char key[2] = { *text, 0 };
        KeyCode code = XKeysymToKeycode(display, XStringToKeysym(key));

        if (!code || !XTestFakeKeyEvent(display, code, True, CurrentTime) ||
            !XTestFakeKeyEvent(display, code, False, CurrentTime)) {
            return 0;
        }
    }
    return 1;
}

static int focus(Display *display, Window window)
{
    XEvent event = {0};

    event.xclient.type = ClientMessage;
    event.xclient.window = window;
    event.xclient.message_type = XInternAtom(display, "WM_PROTOCOLS", False);
    event.xclient.format = 32;
    event.xclient.data.l[0] = XInternAtom(display, "WM_TAKE_FOCUS", False);
    event.xclient.data.l[1] = CurrentTime;
    XSendEvent(display, window, False, NoEventMask, &event);
    XRaiseWindow(display, window);
    XSetInputFocus(display, window, RevertToParent, CurrentTime);
    return 1;
}

static int close_window(Display *display, Window window)
{
    XEvent event = {0};

    event.xclient.type = ClientMessage;
    event.xclient.window = window;
    event.xclient.message_type = XInternAtom(display, "WM_PROTOCOLS", False);
    event.xclient.format = 32;
    event.xclient.data.l[0] = XInternAtom(display, "WM_DELETE_WINDOW", False);
    event.xclient.data.l[1] = CurrentTime;
    return XSendEvent(display, window, False, NoEventMask, &event);
}

static unsigned long number(const char *text, unsigned long limit)
{
    char *end;
    unsigned long value;

    errno = 0;
    value = strtoul(text, &end, 0);
    if (errno || end == text || *end || *text == '-' || value > limit) {
        fprintf(stderr, "invalid coordinate or window: %s\n", text);
        exit(2);
    }
    return value;
}

int main(int argc, char **argv)
{
    Display *display = XOpenDisplay(NULL);
    int ok = 0;

    if (!display) {
        fprintf(stderr, "cannot open X display\n");
        return 1;
    }
    if (argc == 4 && !strcmp(argv[1], "click")) {
        ok = click(display, number(argv[2], INT_MAX - 1), number(argv[3], INT_MAX));
    } else if (argc == 3 && !strcmp(argv[1], "type")) {
        ok = type(display, argv[2]);
    } else if (argc == 3 && !strcmp(argv[1], "key")) {
        KeyCode code = XKeysymToKeycode(display, XStringToKeysym(argv[2]));
        ok = code && XTestFakeKeyEvent(display, code, True, CurrentTime) &&
             XTestFakeKeyEvent(display, code, False, CurrentTime);
    } else if (argc == 3 && !strcmp(argv[1], "focus")) {
        ok = focus(display, number(argv[2], UINT_MAX));
    } else if (argc == 3 && !strcmp(argv[1], "close")) {
        ok = close_window(display, number(argv[2], UINT_MAX));
    } else {
        fprintf(stderr, "usage: %s click X Y | type TEXT | key KEYSYM | focus WINDOW | close WINDOW\n", argv[0]);
    }
    XSync(display, False);
    usleep(100000);
    XCloseDisplay(display);
    if (!ok) {
        fprintf(stderr, "XTest operation failed\n");
    }
    return !ok;
}
