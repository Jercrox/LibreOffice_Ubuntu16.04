#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <semaphore.h>
#include <spawn.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include <atk/atk.h>
#include <gdk/gdk.h>
#include <gio/gio.h>
#include <gtk/gtk.h>

/* =========================================================================
 * 1. GLIBC >= 2.25..2.34 & libm compatibility shims for Ubuntu 16.04 (2.23)
 * ========================================================================= */

#ifndef SYS_gettid
#define SYS_gettid 186
#endif
#ifndef SYS_getrandom
#define SYS_getrandom 318
#endif
#ifndef SYS_memfd_create
#define SYS_memfd_create 319
#endif
#ifndef SYS_copy_file_range
#define SYS_copy_file_range 326
#endif
#ifndef SYS_preadv2
#define SYS_preadv2 327
#endif
#ifndef SYS_pwritev2
#define SYS_pwritev2 328
#endif
#ifndef SYS_close_range
#define SYS_close_range 436
#endif

#ifndef GRND_NONBLOCK
#define GRND_NONBLOCK 0x0001
#endif
#ifndef GRND_RANDOM
#define GRND_RANDOM 0x0002
#endif
#ifndef CLOSE_RANGE_CLOEXEC
#define CLOSE_RANGE_CLOEXEC (1U << 2)
#endif

/* Always indicate multi-threaded process so libstdc++ uses atomic refcounts. */
__attribute__((visibility("default"))) char __libc_single_threaded = 0;

pid_t gettid(void) {
    return (pid_t)syscall(SYS_gettid);
}

double fdiv(double x, double y) {
    return x / y;
}

ssize_t getrandom(void *buf, size_t buflen, unsigned int flags) {
    long ret;
    do {
        ret = syscall(SYS_getrandom, buf, buflen, flags);
    } while (ret < 0 && errno == EINTR);
    if (ret >= 0 || errno != ENOSYS) {
        return (ssize_t)ret;
    }
    const char *dev = (flags & GRND_RANDOM) ? "/dev/random" : "/dev/urandom";
    int oflags = O_RDONLY | O_CLOEXEC | ((flags & GRND_NONBLOCK) ? O_NONBLOCK : 0);
    int fd = open(dev, oflags);
    if (fd < 0) {
        return -1;
    }
    ssize_t n;
    do {
        n = read(fd, buf, buflen);
    } while (n < 0 && errno == EINTR);
    int saved = errno;
    close(fd);
    errno = saved;
    return n;
}

int getentropy(void *buffer, size_t length) {
    if (length > 256) {
        errno = EIO;
        return -1;
    }
    uint8_t *p = (uint8_t *)buffer;
    size_t remaining = length;
    while (remaining > 0) {
        ssize_t n = getrandom(p, remaining, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        p += n;
        remaining -= (size_t)n;
    }
    return 0;
}

void explicit_bzero(void *s, size_t n) {
    volatile unsigned char *p = (volatile unsigned char *)s;
    while (n--) {
        *p++ = 0;
    }
    __asm__ __volatile__("" : : "r"(s) : "memory");
}

void __explicit_bzero_chk(void *dst, size_t len, size_t dstlen) {
    if (len > dstlen) {
        abort();
    }
    explicit_bzero(dst, len);
}

int memfd_create(const char *name, unsigned int flags) {
    return (int)syscall(SYS_memfd_create, name, flags);
}

int fcntl64(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    unsigned long arg = va_arg(ap, unsigned long);
    va_end(ap);
    return fcntl(fd, cmd, arg);
}

ssize_t copy_file_range(int fd_in, off64_t *off_in,
                        int fd_out, off64_t *off_out,
                        size_t len, unsigned int flags) {
    long ret = syscall(SYS_copy_file_range, fd_in, off_in, fd_out, off_out, len, flags);
    if (ret >= 0 || (errno != ENOSYS && errno != EXDEV)) {
        return (ssize_t)ret;
    }
    if (flags != 0) {
        errno = EINVAL;
        return -1;
    }
    char buf[65536];
    size_t total = 0;
    while (total < len) {
        size_t chunk = len - total;
        if (chunk > sizeof(buf)) {
            chunk = sizeof(buf);
        }
        ssize_t nread;
        do {
            if (off_in) {
                nread = pread64(fd_in, buf, chunk, *off_in);
            } else {
                nread = read(fd_in, buf, chunk);
            }
        } while (nread < 0 && errno == EINTR);
        if (nread < 0) {
            return total > 0 ? (ssize_t)total : -1;
        }
        if (nread == 0) {
            break;
        }
        size_t written = 0;
        while (written < (size_t)nread) {
            ssize_t nw;
            do {
                if (off_out) {
                    nw = pwrite64(fd_out, buf + written, (size_t)nread - written, *off_out);
                } else {
                    nw = write(fd_out, buf + written, (size_t)nread - written);
                }
            } while (nw < 0 && errno == EINTR);
            if (nw <= 0) {
                return total > 0 ? (ssize_t)total : -1;
            }
            if (off_out) {
                *off_out += nw;
            }
            written += (size_t)nw;
        }
        if (off_in) {
            *off_in += nread;
        }
        total += (size_t)nread;
    }
    return (ssize_t)total;
}

ssize_t preadv64v2(int fd, const struct iovec *iov, int iovcnt, off64_t offset, int flags) {
    if (flags == 0) {
        if (offset == (off64_t)-1) {
            return readv(fd, iov, iovcnt);
        }
        return preadv64(fd, iov, iovcnt, offset);
    }
    long ret = syscall(SYS_preadv2, fd, iov, iovcnt, (unsigned long)offset, 0UL, flags);
    if (ret < 0 && errno == ENOSYS) {
        if (offset == (off64_t)-1) {
            return readv(fd, iov, iovcnt);
        }
        return preadv64(fd, iov, iovcnt, offset);
    }
    return (ssize_t)ret;
}

ssize_t pwritev64v2(int fd, const struct iovec *iov, int iovcnt, off64_t offset, int flags) {
    if (flags == 0) {
        if (offset == (off64_t)-1) {
            return writev(fd, iov, iovcnt);
        }
        return pwritev64(fd, iov, iovcnt, offset);
    }
    long ret = syscall(SYS_pwritev2, fd, iov, iovcnt, (unsigned long)offset, 0UL, flags);
    if (ret < 0 && errno == ENOSYS) {
        if (offset == (off64_t)-1) {
            return writev(fd, iov, iovcnt);
        }
        return pwritev64(fd, iov, iovcnt, offset);
    }
    return (ssize_t)ret;
}

int close_range(unsigned int first, unsigned int last, unsigned int flags) {
    long ret = syscall(SYS_close_range, first, last, flags);
    if (ret == 0 || errno != ENOSYS) {
        return (int)ret;
    }
    if (first > last) {
        errno = EINVAL;
        return -1;
    }
    DIR *dir = opendir("/proc/self/fd");
    if (dir) {
        int dfd = dirfd(dir);
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            if (ent->d_name[0] < '0' || ent->d_name[0] > '9') {
                continue;
            }
            char *end = NULL;
            unsigned long fd = strtoul(ent->d_name, &end, 10);
            if (!end || *end != '\0' || fd > (unsigned long)INT_MAX) {
                continue;
            }
            if ((int)fd == dfd) {
                continue;
            }
            if (fd >= first && fd <= last) {
                if (flags & CLOSE_RANGE_CLOEXEC) {
                    int f = fcntl((int)fd, F_GETFD);
                    if (f >= 0) {
                        fcntl((int)fd, F_SETFD, f | FD_CLOEXEC);
                    }
                } else {
                    close((int)fd);
                }
            }
        }
        closedir(dir);
        return 0;
    }
    long maxfd = sysconf(_SC_OPEN_MAX);
    if (maxfd <= 0 || maxfd > 65536) {
        maxfd = 65536;
    }
    unsigned long lim = (last < (unsigned long)maxfd - 1) ? last : (unsigned long)maxfd - 1;
    for (unsigned long fd = first; fd <= lim; fd++) {
        if (flags & CLOSE_RANGE_CLOEXEC) {
            int f = fcntl((int)fd, F_GETFD);
            if (f >= 0) {
                fcntl((int)fd, F_SETFD, f | FD_CLOEXEC);
            }
        } else {
            close((int)fd);
        }
    }
    return 0;
}

void closefrom(int lowfd) {
    int saved = errno;
    if (lowfd < 0) {
        lowfd = 0;
    }
    close_range((unsigned int)lowfd, ~0U, 0);
    errno = saved;
}

int posix_spawn_file_actions_addclosefrom_np(posix_spawn_file_actions_t *file_actions, int lowfd) {
    if (!file_actions) {
        return EINVAL;
    }
    if (lowfd < 0) {
        return EBADF;
    }
    DIR *dir = opendir("/proc/self/fd");
    if (dir) {
        int dfd = dirfd(dir);
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            if (ent->d_name[0] < '0' || ent->d_name[0] > '9') {
                continue;
            }
            char *end = NULL;
            unsigned long fd = strtoul(ent->d_name, &end, 10);
            if (!end || *end != '\0' || fd > (unsigned long)INT_MAX) {
                continue;
            }
            if ((int)fd == dfd || (int)fd < lowfd) {
                continue;
            }
            int rc = posix_spawn_file_actions_addclose(file_actions, (int)fd);
            if (rc != 0) {
                closedir(dir);
                return rc;
            }
        }
        closedir(dir);
        return 0;
    }
    for (int fd = lowfd; fd < 1024; fd++) {
        if (fcntl(fd, F_GETFD) >= 0) {
            int rc = posix_spawn_file_actions_addclose(file_actions, fd);
            if (rc != 0) {
                return rc;
            }
        }
    }
    return 0;
}

static int convert_clock_to_realtime(clockid_t clock_id,
                                     const struct timespec *abstime,
                                     struct timespec *rt_abstime) {
    if (!abstime || abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000L) {
        return EINVAL;
    }
    if (clock_id == CLOCK_REALTIME) {
        *rt_abstime = *abstime;
        return 0;
    }
    struct timespec now_clk, now_rt;
    if (clock_gettime(clock_id, &now_clk) != 0 || clock_gettime(CLOCK_REALTIME, &now_rt) != 0) {
        return EINVAL;
    }
    time_t dsec = abstime->tv_sec - now_clk.tv_sec;
    long dnsec = abstime->tv_nsec - now_clk.tv_nsec;
    if (dnsec < 0) {
        dsec -= 1;
        dnsec += 1000000000L;
    }
    if (dsec < 0) {
        *rt_abstime = now_rt;
        return 0;
    }
    rt_abstime->tv_sec = now_rt.tv_sec + dsec;
    rt_abstime->tv_nsec = now_rt.tv_nsec + dnsec;
    if (rt_abstime->tv_nsec >= 1000000000L) {
        rt_abstime->tv_sec += 1;
        rt_abstime->tv_nsec -= 1000000000L;
    }
    return 0;
}

int pthread_cond_clockwait(pthread_cond_t *cond,
                           pthread_mutex_t *mutex,
                           clockid_t clock_id,
                           const struct timespec *abstime) {
    struct timespec rt;
    int rc = convert_clock_to_realtime(clock_id, abstime, &rt);
    if (rc != 0) {
        return rc;
    }
    return pthread_cond_timedwait(cond, mutex, &rt);
}

int sem_clockwait(sem_t *sem, clockid_t clock_id, const struct timespec *abstime) {
    struct timespec rt;
    int rc = convert_clock_to_realtime(clock_id, abstime, &rt);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    return sem_timedwait(sem, &rt);
}

/* =========================================================================
 * 2. ATK / GLib / GDK 3.22 / GTK 3.22 shims for Ubuntu 16.04 (GTK 3.18.9)
 * ========================================================================= */

void atk_object_set_accessible_id(AtkObject *accessible, const gchar *id) {
    if (!accessible || !G_IS_OBJECT(accessible)) {
        return;
    }
    g_object_set_data_full(G_OBJECT(accessible), "compat-atk-accessible-id",
                           g_strdup(id), g_free);
}

const gchar *atk_object_get_accessible_id(AtkObject *accessible) {
    if (!accessible || !G_IS_OBJECT(accessible)) {
        return NULL;
    }
    return (const gchar *)g_object_get_data(G_OBJECT(accessible), "compat-atk-accessible-id");
}

void g_task_set_name(GTask *task, const gchar *name) {
    if (!task || !G_IS_OBJECT(task)) {
        return;
    }
    g_object_set_data_full(G_OBJECT(task), "compat-gtask-name",
                           g_strdup(name), g_free);
}

const gchar *g_task_get_name(GTask *task) {
    if (!task || !G_IS_OBJECT(task)) {
        return NULL;
    }
    return (const gchar *)g_object_get_data(G_OBJECT(task), "compat-gtask-name");
}

typedef struct {
    GObject parent_instance;
    GdkScreen *screen;
    int num;
    gchar *model;
} CompatGdkMonitor;

typedef struct {
    GObjectClass parent_class;
} CompatGdkMonitorClass;

G_DEFINE_TYPE(CompatGdkMonitor, compat_gdk_monitor, G_TYPE_OBJECT)

static void compat_gdk_monitor_finalize(GObject *obj) {
    CompatGdkMonitor *self = (CompatGdkMonitor *)obj;
    g_free(self->model);
    self->model = NULL;
    G_OBJECT_CLASS(compat_gdk_monitor_parent_class)->finalize(obj);
}

static void compat_gdk_monitor_class_init(CompatGdkMonitorClass *klass) {
    G_OBJECT_CLASS(klass)->finalize = compat_gdk_monitor_finalize;
}

static void compat_gdk_monitor_init(CompatGdkMonitor *self) {
    (void)self;
}

typedef struct {
    GObject parent_instance;
    GdkDisplay *display;
    GdkDeviceManager *dm;
} CompatGdkSeat;

typedef struct {
    GObjectClass parent_class;
} CompatGdkSeatClass;

G_DEFINE_TYPE(CompatGdkSeat, compat_gdk_seat, G_TYPE_OBJECT)

static void compat_gdk_seat_class_init(CompatGdkSeatClass *klass) {
    (void)klass;
}

static void compat_gdk_seat_init(CompatGdkSeat *self) {
    (void)self;
}

static GMutex compat_gdk_lock;

int gdk_display_get_n_monitors(GdkDisplay *display) {
    GdkScreen *scr = display ? gdk_display_get_default_screen(display) : gdk_screen_get_default();
    return scr ? gdk_screen_get_n_monitors(scr) : 0;
}

CompatGdkMonitor *gdk_display_get_monitor(GdkDisplay *display, int monitor_num) {
    if (!display) {
        display = gdk_display_get_default();
    }
    GdkScreen *scr = display ? gdk_display_get_default_screen(display) : gdk_screen_get_default();
    if (!scr) {
        return NULL;
    }
    int n = gdk_screen_get_n_monitors(scr);
    if (monitor_num < 0 || monitor_num >= n) {
        return NULL;
    }
    g_mutex_lock(&compat_gdk_lock);
    GPtrArray *arr = g_object_get_data(G_OBJECT(display), "compat-gdk-monitors");
    if (!arr || (int)arr->len != n) {
        arr = g_ptr_array_new_with_free_func(g_object_unref);
        for (int i = 0; i < n; i++) {
            CompatGdkMonitor *m = g_object_new(compat_gdk_monitor_get_type(), NULL);
            m->screen = scr;
            m->num = i;
            m->model = gdk_screen_get_monitor_plug_name(scr, i);
            g_ptr_array_add(arr, m);
        }
        g_object_set_data_full(G_OBJECT(display), "compat-gdk-monitors", arr, (GDestroyNotify)g_ptr_array_unref);
    }
    CompatGdkMonitor *ret = (CompatGdkMonitor *)g_ptr_array_index(arr, (guint)monitor_num);
    g_mutex_unlock(&compat_gdk_lock);
    return ret;
}

CompatGdkMonitor *gdk_display_get_primary_monitor(GdkDisplay *display) {
    GdkScreen *scr = display ? gdk_display_get_default_screen(display) : gdk_screen_get_default();
    if (!scr) {
        return NULL;
    }
    return gdk_display_get_monitor(display, gdk_screen_get_primary_monitor(scr));
}

CompatGdkMonitor *gdk_display_get_monitor_at_window(GdkDisplay *display, GdkWindow *window) {
    GdkScreen *scr = display ? gdk_display_get_default_screen(display) : gdk_screen_get_default();
    if (!scr || !window) {
        return gdk_display_get_primary_monitor(display);
    }
    return gdk_display_get_monitor(display, gdk_screen_get_monitor_at_window(scr, window));
}

void gdk_monitor_get_geometry(CompatGdkMonitor *monitor, GdkRectangle *geometry) {
    if (!geometry) {
        return;
    }
    if (!monitor || !monitor->screen) {
        memset(geometry, 0, sizeof(*geometry));
        return;
    }
    gdk_screen_get_monitor_geometry(monitor->screen, monitor->num, geometry);
}

void gdk_monitor_get_workarea(CompatGdkMonitor *monitor, GdkRectangle *workarea) {
    if (!workarea) {
        return;
    }
    if (!monitor || !monitor->screen) {
        memset(workarea, 0, sizeof(*workarea));
        return;
    }
    gdk_screen_get_monitor_workarea(monitor->screen, monitor->num, workarea);
}

int gdk_monitor_get_scale_factor(CompatGdkMonitor *monitor) {
    if (!monitor || !monitor->screen) {
        return 1;
    }
    int sf = gdk_screen_get_monitor_scale_factor(monitor->screen, monitor->num);
    return sf > 0 ? sf : 1;
}

CompatGdkSeat *gdk_display_get_default_seat(GdkDisplay *display) {
    if (!display) {
        display = gdk_display_get_default();
    }
    if (!display) {
        return NULL;
    }
    g_mutex_lock(&compat_gdk_lock);
    CompatGdkSeat *seat = g_object_get_data(G_OBJECT(display), "compat-gdk-seat");
    if (!seat) {
        seat = g_object_new(compat_gdk_seat_get_type(), NULL);
        seat->display = display;
        seat->dm = gdk_display_get_device_manager(display);
        g_object_set_data_full(G_OBJECT(display), "compat-gdk-seat", seat, g_object_unref);
    }
    g_mutex_unlock(&compat_gdk_lock);
    return seat;
}

GdkDevice *gdk_seat_get_pointer(CompatGdkSeat *seat) {
    if (!seat || !seat->dm) {
        return NULL;
    }
    return gdk_device_manager_get_client_pointer(seat->dm);
}

GdkDevice *gdk_seat_get_keyboard(CompatGdkSeat *seat) {
    GdkDevice *ptr = gdk_seat_get_pointer(seat);
    return ptr ? gdk_device_get_associated_device(ptr) : NULL;
}

typedef void (*CompatSeatGrabPrepareFunc)(CompatGdkSeat *seat, GdkWindow *window, gpointer user_data);

GdkGrabStatus gdk_seat_grab(CompatGdkSeat *seat,
                            GdkWindow *window,
                            int capabilities,
                            gboolean owner_events,
                            GdkCursor *cursor,
                            const GdkEvent *event,
                            CompatSeatGrabPrepareFunc prepare_func,
                            gpointer prepare_func_data) {
    if (prepare_func) {
        prepare_func(seat, window, prepare_func_data);
    }
    if (!seat || !window) {
        return (GdkGrabStatus)5; /* GDK_GRAB_FAILED */
    }
    guint32 etime = event ? gdk_event_get_time(event) : GDK_CURRENT_TIME;
    GdkGrabStatus st = GDK_GRAB_SUCCESS;
    if (capabilities & 0x7) {
        GdkDevice *ptr = gdk_seat_get_pointer(seat);
        if (ptr) {
            st = gdk_device_grab(ptr, window, GDK_OWNERSHIP_NONE, owner_events,
                                 GDK_ALL_EVENTS_MASK, cursor, etime);
        }
    }
    if (st == GDK_GRAB_SUCCESS && (capabilities & 0x8)) {
        GdkDevice *kbd = gdk_seat_get_keyboard(seat);
        if (kbd) {
            st = gdk_device_grab(kbd, window, GDK_OWNERSHIP_NONE, owner_events,
                                 GDK_KEY_PRESS_MASK | GDK_KEY_RELEASE_MASK, NULL, etime);
            if (st != GDK_GRAB_SUCCESS && (capabilities & 0x7)) {
                GdkDevice *ptr = gdk_seat_get_pointer(seat);
                if (ptr) {
                    gdk_device_ungrab(ptr, etime);
                }
            }
        }
    }
    return st;
}

void gdk_seat_ungrab(CompatGdkSeat *seat) {
    if (!seat) {
        return;
    }
    GdkDevice *ptr = gdk_seat_get_pointer(seat);
    if (ptr) {
        gdk_device_ungrab(ptr, GDK_CURRENT_TIME);
    }
    GdkDevice *kbd = gdk_seat_get_keyboard(seat);
    if (kbd) {
        gdk_device_ungrab(kbd, GDK_CURRENT_TIME);
    }
}

static void compute_gravity_point(const GdkRectangle *r, GdkGravity g, gint *x, gint *y) {
    gint rx = r->x, ry = r->y;
    switch (g) {
        case GDK_GRAVITY_NORTH_EAST:
        case GDK_GRAVITY_EAST:
        case GDK_GRAVITY_SOUTH_EAST:
            rx += r->width;
            break;
        case GDK_GRAVITY_NORTH:
        case GDK_GRAVITY_CENTER:
        case GDK_GRAVITY_SOUTH:
            rx += r->width / 2;
            break;
        default:
            break;
    }
    switch (g) {
        case GDK_GRAVITY_SOUTH_WEST:
        case GDK_GRAVITY_SOUTH:
        case GDK_GRAVITY_SOUTH_EAST:
            ry += r->height;
            break;
        case GDK_GRAVITY_WEST:
        case GDK_GRAVITY_CENTER:
        case GDK_GRAVITY_EAST:
            ry += r->height / 2;
            break;
        default:
            break;
    }
    *x = rx;
    *y = ry;
}

void gdk_window_move_to_rect(GdkWindow *window,
                             const GdkRectangle *rect,
                             GdkGravity rect_anchor,
                             GdkGravity window_anchor,
                             int anchor_hints,
                             gint rect_anchor_dx,
                             gint rect_anchor_dy) {
    (void)anchor_hints;
    if (!window || !rect) {
        return;
    }
    gint ax = 0, ay = 0;
    compute_gravity_point(rect, rect_anchor, &ax, &ay);
    ax += rect_anchor_dx;
    ay += rect_anchor_dy;

    GdkRectangle win_r = {0, 0, gdk_window_get_width(window), gdk_window_get_height(window)};
    gint wx = 0, wy = 0;
    compute_gravity_point(&win_r, window_anchor, &wx, &wy);

    gint px = 0, py = 0;
    gpointer wptr = NULL;
    gdk_window_get_user_data(window, &wptr);
    if (wptr && GTK_IS_WINDOW(wptr)) {
        GtkWindow *tr = gtk_window_get_transient_for(GTK_WINDOW(wptr));
        if (tr) {
            GdkWindow *tw = gtk_widget_get_window(GTK_WIDGET(tr));
            if (tw) {
                gdk_window_get_origin(tw, &px, &py);
            }
        }
    }
    gdk_window_move(window, px + ax - wx, py + ay - wy);
}

typedef struct {
    GdkWindow *rect_window;
    GdkRectangle rect;
    GdkGravity rect_anchor;
    GdkGravity menu_anchor;
} CompatMenuPosData;

static void compat_menu_pos_func(GtkMenu *menu, gint *x, gint *y, gboolean *push_in, gpointer user_data) {
    CompatMenuPosData *d = (CompatMenuPosData *)user_data;
    gint wx = 0, wy = 0;
    if (d->rect_window) {
        gdk_window_get_origin(d->rect_window, &wx, &wy);
    }
    gint ax = 0, ay = 0;
    compute_gravity_point(&d->rect, d->rect_anchor, &ax, &ay);

    GtkRequisition req;
    gtk_widget_get_preferred_size(GTK_WIDGET(menu), NULL, &req);
    GdkRectangle menu_r = {0, 0, req.width, req.height};
    gint mx = 0, my = 0;
    compute_gravity_point(&menu_r, d->menu_anchor, &mx, &my);

    *x = wx + ax - mx;
    *y = wy + ay - my;
    *push_in = TRUE;
}

void gtk_menu_popup_at_rect(GtkMenu *menu,
                            GdkWindow *rect_window,
                            const GdkRectangle *rect,
                            GdkGravity rect_anchor,
                            GdkGravity menu_anchor,
                            const GdkEvent *trigger_event) {
    CompatMenuPosData *d = g_new0(CompatMenuPosData, 1);
    d->rect_window = rect_window;
    if (rect) {
        d->rect = *rect;
    }
    d->rect_anchor = rect_anchor;
    d->menu_anchor = menu_anchor;
    g_object_set_data_full(G_OBJECT(menu), "compat-menu-pos", d, g_free);

    guint button = 0;
    guint32 etime = GDK_CURRENT_TIME;
    if (trigger_event) {
        etime = gdk_event_get_time(trigger_event);
        if (trigger_event->type == GDK_BUTTON_PRESS || trigger_event->type == GDK_BUTTON_RELEASE) {
            button = trigger_event->button.button;
        }
    }
    gtk_menu_popup(menu, NULL, NULL, compat_menu_pos_func, d, button, etime);
}

void gtk_popover_popup(GtkPopover *popover) {
    if (popover) {
        gtk_widget_show(GTK_WIDGET(popover));
    }
}

void gtk_popover_popdown(GtkPopover *popover) {
    if (popover) {
        gtk_widget_hide(GTK_WIDGET(popover));
    }
}

/* GTK_POPOVER_CONSTRAINT_NONE = 0, GTK_POPOVER_CONSTRAINT_WINDOW = 1 (default). */
void gtk_popover_set_constrain_to(GtkPopover *popover, int constraint) {
    if (!popover || !G_IS_OBJECT(popover)) {
        return;
    }
    g_object_set_data(G_OBJECT(popover), "compat-popover-constrain",
                      GINT_TO_POINTER(constraint + 1));
}

int gtk_popover_get_constrain_to(GtkPopover *popover) {
    if (!popover || !G_IS_OBJECT(popover)) {
        return 1;
    }
    gpointer v = g_object_get_data(G_OBJECT(popover), "compat-popover-constrain");
    if (!v) {
        return 1;
    }
    return GPOINTER_TO_INT(v) - 1;
}

gboolean gtk_widget_get_focus_on_click(GtkWidget *widget) {
    if (!widget) {
        return TRUE;
    }
    if (GTK_IS_BUTTON(widget)) {
        return gtk_button_get_focus_on_click(GTK_BUTTON(widget));
    }
    gpointer v = g_object_get_data(G_OBJECT(widget), "compat-focus-on-click");
    if (v) {
        return GPOINTER_TO_INT(v) - 1;
    }
    return TRUE;
}

void gtk_widget_path_iter_set_object_name(GtkWidgetPath *path, gint pos, const gchar *name) {
    (void)path;
    (void)pos;
    (void)name;
}

static pthread_once_t compat_style_once = PTHREAD_ONCE_INIT;
static void (*real_style_context_get_valist)(GtkStyleContext *, GtkStateFlags, va_list) = NULL;
static void (*real_style_context_get_style_valist)(GtkStyleContext *, va_list) = NULL;
static void (*real_style_context_get_property)(GtkStyleContext *, const gchar *, GtkStateFlags, GValue *) = NULL;

static void init_style_syms(void) {
    real_style_context_get_valist = (void (*)(GtkStyleContext *, GtkStateFlags, va_list))
        dlsym(RTLD_NEXT, "gtk_style_context_get_valist");
    real_style_context_get_style_valist = (void (*)(GtkStyleContext *, va_list))
        dlsym(RTLD_NEXT, "gtk_style_context_get_style_valist");
    real_style_context_get_property = (void (*)(GtkStyleContext *, const gchar *, GtkStateFlags, GValue *))
        dlsym(RTLD_NEXT, "gtk_style_context_get_property");
}

static void call_real_get_1(GtkStyleContext *ctx, GtkStateFlags state, ...) {
    va_list ap;
    va_start(ap, state);
    real_style_context_get_valist(ctx, state, ap);
    va_end(ap);
}

static void call_real_get_style_1(GtkStyleContext *ctx, ...) {
    va_list ap;
    va_start(ap, ctx);
    real_style_context_get_style_valist(ctx, ap);
    va_end(ap);
}

static gint fallback_min_dim(GtkStyleContext *ctx, const gchar *prop) {
    const GtkWidgetPath *path = ctx ? gtk_style_context_get_path(ctx) : NULL;
    gchar *pstr = path ? gtk_widget_path_to_string(path) : NULL;
    gint val = 0;
    if (pstr) {
        if (strstr(pstr, "separator")) {
            val = 1;
        } else if (strstr(pstr, "arrow")) {
            val = 12;
        } else if (strstr(pstr, "slider")) {
            val = (strcmp(prop, "min-height") == 0) ? 24 : 14;
        } else if (strstr(pstr, "scrollbar")) {
            val = 14;
        }
        g_free(pstr);
    } else if (ctx) {
        if (gtk_style_context_has_class(ctx, "slider")) {
            val = (strcmp(prop, "min-height") == 0) ? 24 : 14;
        } else if (gtk_style_context_has_class(ctx, "scrollbar")) {
            val = 14;
        }
    }
    return val;
}

void gtk_style_context_get_property(GtkStyleContext *context,
                                    const gchar *property,
                                    GtkStateFlags state,
                                    GValue *value) {
    pthread_once(&compat_style_once, init_style_syms);
    if (property && (strcmp(property, "min-width") == 0 || strcmp(property, "min-height") == 0)) {
        if (value) {
            g_value_init(value, G_TYPE_INT);
            g_value_set_int(value, fallback_min_dim(context, property));
        }
        return;
    }
    if (real_style_context_get_property) {
        real_style_context_get_property(context, property, state, value);
    }
}

void gtk_style_context_get_valist(GtkStyleContext *context,
                                  GtkStateFlags state,
                                  va_list args) {
    pthread_once(&compat_style_once, init_style_syms);
    const gchar *prop;
    while ((prop = va_arg(args, const gchar *)) != NULL) {
        gpointer out = va_arg(args, gpointer);
        if (strcmp(prop, "min-width") == 0 || strcmp(prop, "min-height") == 0) {
            if (out) {
                *(gint *)out = fallback_min_dim(context, prop);
            }
        } else if (real_style_context_get_valist) {
            call_real_get_1(context, state, prop, out, NULL);
        }
    }
}

void gtk_style_context_get(GtkStyleContext *context, GtkStateFlags state, ...) {
    va_list ap;
    va_start(ap, state);
    gtk_style_context_get_valist(context, state, ap);
    va_end(ap);
}

void gtk_style_context_get_style_valist(GtkStyleContext *context, va_list args) {
    pthread_once(&compat_style_once, init_style_syms);
    const gchar *prop;
    while ((prop = va_arg(args, const gchar *)) != NULL) {
        gpointer out = va_arg(args, gpointer);
        if (strcmp(prop, "min-width") == 0 || strcmp(prop, "min-height") == 0) {
            if (out) {
                *(gint *)out = 1;
            }
        } else if (real_style_context_get_style_valist) {
            call_real_get_style_1(context, prop, out, NULL);
        }
    }
}

void gtk_style_context_get_style(GtkStyleContext *context, ...) {
    va_list ap;
    va_start(ap, context);
    gtk_style_context_get_style_valist(context, ap);
    va_end(ap);
}
