/*
 * lxsnap - tiny window edge-snapping daemon for X11 (LXQt + Openbox etc.)
 *
 * Drag a window by its title bar and release the mouse at:
 *   left / right screen edge  -> window fills that half of the monitor
 *   top edge                  -> window is maximized
 *   a corner                  -> window fills that quarter
 * Drag a snapped window away and it gets its old size back.
 *
 * Uses no CPU while idle: it blocks in XNextEvent and only wakes on
 * mouse button press/release (XInput2 raw events). No polling, no timers.
 *
 * Build:  gcc -O2 -s -o lxsnap lxsnap.c -lX11 -lXi -lXrandr
 */
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/XInput2.h>
#include <X11/extensions/Xrandr.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define EDGE     2    /* pointer within this many px of an edge triggers a snap */
#define CORNER   80   /* within this many px of a corner -> quarter snap       */
#define MAXSAVED 32   /* how many snapped windows we remember sizes for         */

typedef struct { int x, y, w, h; } Rect;

static Display *dpy;
static Window root;
static int scr_w, scr_h;
static Atom A_ACTIVE, A_EXTENTS, A_STATE, A_MAXV, A_MAXH, A_MOVERESIZE,
            A_CLIENTS, A_STRUT, A_STRUT_P, A_WMSTATE;

/* remembered pre-snap sizes, so dragging out restores the window */
static struct { Window win; int ow, oh; Rect snap; } saved[MAXSAVED];

/* state captured at button press */
static int pressed;
static Window p_frame, p_client;
static Rect p_frame_geo;
static int p_was_max;

static int ignore_errors(Display *d, XErrorEvent *e) { (void)d; (void)e; return 0; }

static long *getprop(Window w, Atom a, unsigned long *n)
{
    Atom type; int fmt; unsigned long after; unsigned char *data = NULL;
    *n = 0;
    if (XGetWindowProperty(dpy, w, a, 0, 1024, False, AnyPropertyType, &type,
                           &fmt, n, &after, &data) != Success || !data)
        return NULL;
    if (fmt != 32) { XFree(data); *n = 0; return NULL; }
    return (long *)data;
}

static int has_prop(Window w, Atom a)
{
    Atom type = None; int fmt; unsigned long n, after; unsigned char *data = NULL;
    XGetWindowProperty(dpy, w, a, 0, 0, False, AnyPropertyType, &type, &fmt,
                       &n, &after, &data);
    if (data) XFree(data);
    return type != None;
}

static void extents(Window w, long e[4])   /* left, right, top, bottom */
{
    unsigned long n; long *p = getprop(w, A_EXTENTS, &n);
    if (p && n >= 4) memcpy(e, p, 4 * sizeof(long));
    else e[0] = e[1] = e[2] = e[3] = 0;
    if (p) XFree(p);
}

static int geometry(Window w, Rect *r)     /* position relative to root */
{
    Window dummy; int x, y; unsigned int ww, hh, bw, d;
    if (!XGetGeometry(dpy, w, &dummy, &x, &y, &ww, &hh, &bw, &d)) return 0;
    if (!XTranslateCoordinates(dpy, w, root, 0, 0, &x, &y, &dummy)) return 0;
    r->x = x; r->y = y; r->w = (int)ww; r->h = (int)hh;
    return 1;
}

/* find the client window (has WM_STATE) inside a WM frame */
static Window find_client(Window w, int depth)
{
    Window rt, par, *kids = NULL, found = None; unsigned int n;
    if (has_prop(w, A_WMSTATE)) return w;
    if (depth > 4 || !XQueryTree(dpy, w, &rt, &par, &kids, &n)) return None;
    for (unsigned int i = n; i-- > 0 && !found; )
        found = find_client(kids[i], depth + 1);
    if (kids) XFree(kids);
    return found;
}

static int is_maximized(Window w)
{
    unsigned long n; long *p = getprop(w, A_STATE, &n); int v = 0, h = 0;
    for (unsigned long i = 0; p && i < n; i++) {
        if ((Atom)p[i] == A_MAXV) v = 1;
        if ((Atom)p[i] == A_MAXH) h = 1;
    }
    if (p) XFree(p);
    return v && h;
}

static int is_dock_or_desktop(Window w)
{
    Atom t = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False);
    Atom dock = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DOCK", False);
    Atom desk = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DESKTOP", False);
    unsigned long n; long *p = getprop(w, t, &n); int r = 0;
    for (unsigned long i = 0; p && i < n; i++)
        if ((Atom)p[i] == dock || (Atom)p[i] == desk) r = 1;
    if (p) XFree(p);
    return r;
}

/* monitor under the pointer */
static Rect monitor_at(int px, int py)
{
    Rect r = { 0, 0, scr_w, scr_h }; int n = 0;
    XRRMonitorInfo *m = XRRGetMonitors(dpy, root, True, &n);
    for (int i = 0; m && i < n; i++)
        if (px >= m[i].x && px < m[i].x + m[i].width &&
            py >= m[i].y && py < m[i].y + m[i].height) {
            r.x = m[i].x; r.y = m[i].y; r.w = m[i].width; r.h = m[i].height;
            break;
        }
    if (m) XRRFreeMonitors(m);
    return r;
}

/* monitor area minus panels (reads each window's strut, per monitor) */
static Rect usable(Rect mon)
{
    int l = mon.x, t = mon.y, r = mon.x + mon.w, b = mon.y + mon.h;
    unsigned long n; long *cl = getprop(root, A_CLIENTS, &n);
    for (unsigned long i = 0; cl && i < n; i++) {
        unsigned long k; long s[12] = { 0 };
        long *p = getprop((Window)cl[i], A_STRUT_P, &k);
        if (p && k >= 12) memcpy(s, p, sizeof s);
        else {
            if (p) XFree(p);
            p = getprop((Window)cl[i], A_STRUT, &k);
            if (p && k >= 4) {
                memcpy(s, p, 4 * sizeof(long));
                s[4] = s[6] = 0; s[5] = s[7] = scr_h - 1;
                s[8] = s[10] = 0; s[9] = s[11] = scr_w - 1;
            }
        }
        if (p) XFree(p);
        /* left/right struts span y-range s[4..7]; top/bottom span x-range s[8..11] */
        if (s[0] > mon.x && s[5] >= mon.y && s[4] < mon.y + mon.h && s[0] > l) l = s[0];
        if (s[1] && scr_w - s[1] < mon.x + mon.w && s[7] >= mon.y && s[6] < mon.y + mon.h
            && scr_w - s[1] < r) r = scr_w - s[1];
        if (s[2] > mon.y && s[9] >= mon.x && s[8] < mon.x + mon.w && s[2] > t) t = s[2];
        if (s[3] && scr_h - s[3] < mon.y + mon.h && s[11] >= mon.x && s[10] < mon.x + mon.w
            && scr_h - s[3] < b) b = scr_h - s[3];
    }
    if (cl) XFree(cl);
    Rect u = { l, t, r - l, b - t };
    return (u.w > 100 && u.h > 100) ? u : mon;
}

static void send_msg(Window w, Atom type, long a, long b, long c, long d, long e)
{
    XEvent ev; memset(&ev, 0, sizeof ev);
    ev.xclient.type = ClientMessage;
    ev.xclient.window = w;
    ev.xclient.message_type = type;
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = a; ev.xclient.data.l[1] = b; ev.xclient.data.l[2] = c;
    ev.xclient.data.l[3] = d; ev.xclient.data.l[4] = e;
    XSendEvent(dpy, root, False, SubstructureRedirectMask | SubstructureNotifyMask, &ev);
}

static void set_max(Window w, int on)
{
    send_msg(w, A_STATE, on ? 1 : 0, (long)A_MAXV, (long)A_MAXH, 2, 0);
}

/* move/resize so the *outer* frame covers r */
static void place(Window w, Rect r)
{
    long e[4]; extents(w, e);
    int cw = r.w - (int)(e[0] + e[1]), ch = r.h - (int)(e[2] + e[3]);
    if (cw < 1 || ch < 1) return;
    send_msg(w, A_MOVERESIZE, NorthWestGravity | (0xF << 8) | (2 << 12),
             r.x, r.y, cw, ch);
}

static int find_saved(Window w)
{
    for (int i = 0; i < MAXSAVED; i++) if (saved[i].win == w) return i;
    return -1;
}

static void remember(Window w, int ow, int oh, Rect snap)
{
    int i = find_saved(w);
    if (i < 0) {                             /* new entry: free slot or overwrite oldest */
        for (i = 0; i < MAXSAVED && saved[i].win; i++) ;
        if (i == MAXSAVED) { memmove(saved, saved + 1, sizeof saved - sizeof saved[0]); i = MAXSAVED - 1; }
        saved[i].win = w; saved[i].ow = ow; saved[i].oh = oh;
    }
    saved[i].snap = snap;                    /* keep the original size on re-snap */
}

static void on_press(void)
{
    Window rt, child; int rx, ry, wx, wy; unsigned int mask;
    pressed = 1; p_frame = p_client = None;
    if (!XQueryPointer(dpy, root, &rt, &child, &rx, &ry, &wx, &wy, &mask) || !child)
        return;
    Window c = find_client(child, 0);
    if (!c || is_dock_or_desktop(c)) return;
    if (!geometry(child, &p_frame_geo)) return;
    p_frame = child; p_client = c;
    p_was_max = is_maximized(c);
}

static void on_release(void)
{
    pressed = 0;
    if (!p_frame) return;
    usleep(30000);                           /* let the WM finish its move first */

    Rect now;
    if (!geometry(p_frame, &now)) return;
    int moved = (now.x != p_frame_geo.x || now.y != p_frame_geo.y);
    int same_size = (now.w == p_frame_geo.w && now.h == p_frame_geo.h);
    if (!moved || !(same_size || p_was_max)) return;   /* click or border-resize */

    Window rt, child; int px, py, wx, wy; unsigned int mask;
    XQueryPointer(dpy, root, &rt, &child, &px, &py, &wx, &wy, &mask);

    Rect mon = monitor_at(px, py), u = usable(mon), t;
    int L = px <= mon.x + EDGE - 1, R = px >= mon.x + mon.w - EDGE;
    int T = py <= mon.y + EDGE - 1, B = py >= mon.y + mon.h - EDGE;
    int nearTop = py < mon.y + CORNER, nearBot = py >= mon.y + mon.h - CORNER;
    int nearL = px < mon.x + CORNER, nearR = px >= mon.x + mon.w - CORNER;
    int hw = u.w / 2, hh = u.h / 2;
    Window w = p_client;

    if ((L && nearTop) || (T && nearL))      t = (Rect){ u.x,      u.y,      hw,       hh };
    else if ((R && nearTop) || (T && nearR)) t = (Rect){ u.x + hw, u.y,      u.w - hw, hh };
    else if ((L && nearBot) || (B && nearL)) t = (Rect){ u.x,      u.y + hh, hw,       u.h - hh };
    else if ((R && nearBot) || (B && nearR)) t = (Rect){ u.x + hw, u.y + hh, u.w - hw, u.h - hh };
    else if (L)                              t = (Rect){ u.x,      u.y,      hw,       u.h };
    else if (R)                              t = (Rect){ u.x + hw, u.y,      u.w - hw, u.h };
    else if (T) { set_max(w, 1); XFlush(dpy); return; }
    else {
        /* dropped elsewhere: if we snapped it before, give it its old size back */
        int i = find_saved(w);
        if (i >= 0) {
            if (same_size && now.w == saved[i].snap.w && now.h == saved[i].snap.h) {
                int nx = px - (int)((long)(px - now.x) * saved[i].ow / (now.w ? now.w : 1));
                place(w, (Rect){ nx, now.y, saved[i].ow, saved[i].oh });
                XFlush(dpy);
            }
            saved[i].win = None;
        }
        return;
    }

    /* original size = size before the drag (unless it was maximized) */
    int i = find_saved(w);
    if (i < 0 && !p_was_max) remember(w, p_frame_geo.w, p_frame_geo.h, t);
    else if (i >= 0) saved[i].snap = t;
    if (p_was_max || is_maximized(w)) set_max(w, 0);
    place(w, t);
    XFlush(dpy);
}

int main(void)
{
    if (!(dpy = XOpenDisplay(NULL))) { fprintf(stderr, "lxsnap: cannot open display\n"); return 1; }
    XSetErrorHandler(ignore_errors);
    root = DefaultRootWindow(dpy);
    scr_w = DisplayWidth(dpy, DefaultScreen(dpy));
    scr_h = DisplayHeight(dpy, DefaultScreen(dpy));

    A_ACTIVE     = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
    A_EXTENTS    = XInternAtom(dpy, "_NET_FRAME_EXTENTS", False);
    A_STATE      = XInternAtom(dpy, "_NET_WM_STATE", False);
    A_MAXV       = XInternAtom(dpy, "_NET_WM_STATE_MAXIMIZED_VERT", False);
    A_MAXH       = XInternAtom(dpy, "_NET_WM_STATE_MAXIMIZED_HORZ", False);
    A_MOVERESIZE = XInternAtom(dpy, "_NET_MOVERESIZE_WINDOW", False);
    A_CLIENTS    = XInternAtom(dpy, "_NET_CLIENT_LIST", False);
    A_STRUT      = XInternAtom(dpy, "_NET_WM_STRUT", False);
    A_STRUT_P    = XInternAtom(dpy, "_NET_WM_STRUT_PARTIAL", False);
    A_WMSTATE    = XInternAtom(dpy, "WM_STATE", False);

    int xi, ev, err, major = 2, minor = 2;   /* 2.1+ gets raw events even during WM grabs */
    if (!XQueryExtension(dpy, "XInputExtension", &xi, &ev, &err) ||
        XIQueryVersion(dpy, &major, &minor) != Success) {
        fprintf(stderr, "lxsnap: XInput2 not available\n"); return 1;
    }
    unsigned char bits[XIMaskLen(XI_LASTEVENT)] = { 0 };
    XISetMask(bits, XI_RawButtonPress);
    XISetMask(bits, XI_RawButtonRelease);
    XIEventMask m = { XIAllMasterDevices, sizeof bits, bits };
    XISelectEvents(dpy, root, &m, 1);

    /* track screen size changes (monitor plugged in, resolution change) */
    XRRSelectInput(dpy, root, RRScreenChangeNotifyMask);
    int rr_ev, rr_err; XRRQueryExtension(dpy, &rr_ev, &rr_err);
    XFlush(dpy);

    unsigned char map[32]; int nmap = XGetPointerMapping(dpy, map, sizeof map);

    for (;;) {
        XEvent e;
        XNextEvent(dpy, &e);                 /* sleeps here: 0% CPU when idle */
        if (e.type == rr_ev + RRScreenChangeNotify) {
            XRRUpdateConfiguration(&e);
            scr_w = DisplayWidth(dpy, DefaultScreen(dpy));
            scr_h = DisplayHeight(dpy, DefaultScreen(dpy));
            nmap = XGetPointerMapping(dpy, map, sizeof map);
            continue;
        }
        if (e.xcookie.type != GenericEvent || e.xcookie.extension != xi ||
            !XGetEventData(dpy, &e.xcookie))
            continue;
        XIRawEvent *re = e.xcookie.data;
        int btn = re->detail;
        if (btn >= 1 && btn <= nmap) btn = map[btn - 1];   /* honour left-handed mapping */
        if (btn == 1) {
            if (e.xcookie.evtype == XI_RawButtonPress && !pressed) on_press();
            else if (e.xcookie.evtype == XI_RawButtonRelease && pressed) on_release();
        }
        XFreeEventData(dpy, &e.xcookie);
    }
}
