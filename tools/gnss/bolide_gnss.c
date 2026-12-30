/*
 * bolide-gnss: prints GPS fixes from the android.hardware.gnss@1.0 HAL.
 *
 * bolide-powerd runs it while a workout needs a position. It starts a
 * once-a-second session and stops the receiver again on SIGTERM, SIGINT or
 * when stdin closes, so a powerd crash cannot leave the receiver on.
 *
 *   bolide-gnss < pipe
 *       fix LAT LON ALTITUDE_M ACCURACY_M SPEED_MPS
 *       sats VISIBLE USED BEST_CN0          (at most every 5 s)
 *   Exit 0 when asked to stop, 2 when the HAL is missing, 3 when it refuses to
 *   start or dies.
 */
#include <gbinder.h>
#include <glib-unix.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

#define GNSS_IFACE "android.hardware.gnss@1.0::IGnss"
#define GNSS_CALLBACK_IFACE "android.hardware.gnss@1.0::IGnssCallback"
#define HAL_WAIT_STEPS 40 /* x 250 ms */
#define DEFAULT_ACCURACY_M 50.0f

enum { GNSS_SET_CALLBACK = 1, GNSS_START, GNSS_STOP, GNSS_CLEANUP, GNSS_INJECT_TIME, GNSS_SET_POSITION_MODE = 8 };
enum { CALLBACK_LOCATION = 1, CALLBACK_SV_STATUS = 3 };
enum { HAS_LAT_LONG = 0x01, HAS_ALTITUDE = 0x02, HAS_SPEED = 0x04, HAS_ACCURACY = 0x10 };
enum { SV_USED_IN_FIX = 0x04 };

typedef struct {
    guint16 flags;
    gdouble latitude, longitude, altitude;
    gfloat speed, bearing, accuracy, vertical_accuracy, speed_accuracy, bearing_accuracy;
    gint64 timestamp;
} GnssLocation;
G_STATIC_ASSERT(sizeof(GnssLocation) == 64);

typedef struct {
    gint16 svid;
    guint8 constellation;
    gfloat cn0, elevation, azimuth, carrier_frequency;
    guint8 flags;
} GnssSvInfo;

typedef struct {
    guint32 count;
    GnssSvInfo list[64];
} GnssSvStatus;
G_STATIC_ASSERT(sizeof(GnssSvStatus) == 1540);

static GMainLoop *loop;
static int exit_code;

static void on_location(GBinderReader *reader)
{
    const GnssLocation *l = gbinder_reader_read_hidl_struct1(reader, sizeof(*l));
    char lat[G_ASCII_DTOSTR_BUF_SIZE], lon[G_ASCII_DTOSTR_BUF_SIZE];
    if (!l || !(l->flags & HAS_LAT_LONG))
        return;
    g_ascii_formatd(lat, sizeof(lat), "%.7f", l->latitude);
    g_ascii_formatd(lon, sizeof(lon), "%.7f", l->longitude);
    printf("fix %s %s %.1f %.1f %.2f\n", lat, lon,
           l->flags & HAS_ALTITUDE ? l->altitude : 0.0,
           l->flags & HAS_ACCURACY ? l->accuracy : DEFAULT_ACCURACY_M,
           l->flags & HAS_SPEED ? l->speed : 0.0);
}

static void on_sv_status(GBinderReader *reader)
{
    static gint64 last_us;
    const gint64 now_us = g_get_monotonic_time();
    const GnssSvStatus *s = gbinder_reader_read_hidl_struct1(reader, sizeof(*s));
    guint used = 0;
    gfloat best = 0;
    if (!s || (last_us && now_us - last_us < 5 * G_USEC_PER_SEC))
        return;
    last_us = now_us;
    for (guint i = 0; i < MIN(s->count, G_N_ELEMENTS(s->list)); i++) {
        used += (s->list[i].flags & SV_USED_IN_FIX) != 0;
        best = MAX(best, s->list[i].cn0);
    }
    printf("sats %u %u %.1f\n", s->count, used, best);
}

static GBinderLocalReply *on_callback(GBinderLocalObject *object, GBinderRemoteRequest *request, guint code,
                                      guint flags, int *status, void *user_data)
{
    GBinderReader reader;
    (void)flags;
    (void)user_data;
    gbinder_remote_request_init_reader(request, &reader);
    if (code == CALLBACK_LOCATION)
        on_location(&reader);
    else if (code == CALLBACK_SV_STATUS)
        on_sv_status(&reader);
    fflush(stdout);
    *status = GBINDER_STATUS_OK;
    return gbinder_local_reply_append_int32(gbinder_local_object_new_reply(object), 0);
}

static gboolean call(GBinderClient *client, guint code, GBinderLocalRequest *request)
{
    int tx_status = 0;
    gint32 status = -1;
    gboolean ok = FALSE;
    GBinderReader reader;
    GBinderRemoteReply *reply = gbinder_client_transact_sync_reply(client, code, request, &tx_status);
    if (!reply)
        return FALSE;
    gbinder_remote_reply_init_reader(reply, &reader);
    if (!gbinder_reader_read_int32(&reader, &status) || status != 0 || !gbinder_reader_read_bool(&reader, &ok))
        ok = FALSE;
    gbinder_remote_reply_unref(reply);
    return ok;
}

static gboolean start_session(GBinderClient *client, GBinderLocalObject *callback)
{
    GBinderWriter writer;
    gboolean ok;
    GBinderLocalRequest *request = gbinder_client_new_request(client);
    gbinder_local_request_append_local_object(request, callback);
    ok = call(client, GNSS_SET_CALLBACK, request);
    gbinder_local_request_unref(request);
    if (!ok)
        return FALSE;

    /* Standalone mode, periodic fixes every 1000 ms, no accuracy or time preference. */
    request = gbinder_client_new_request(client);
    gbinder_local_request_init_writer(request, &writer);
    gbinder_writer_append_int32(&writer, 0);
    gbinder_writer_append_int32(&writer, 0);
    gbinder_writer_append_int32(&writer, 1000);
    gbinder_writer_append_int32(&writer, 0);
    gbinder_writer_append_int32(&writer, 0);
    ok = call(client, GNSS_SET_POSITION_MODE, request);
    gbinder_local_request_unref(request);
    if (!ok)
        return FALSE;

    /* Knowing the time shortens the first fix. A refusal is not fatal. */
    request = gbinder_client_new_request(client);
    gbinder_local_request_init_writer(request, &writer);
    gbinder_writer_append_int64(&writer, g_get_real_time() / 1000);
    gbinder_writer_append_int64(&writer, g_get_monotonic_time() / 1000);
    gbinder_writer_append_int32(&writer, 1000);
    call(client, GNSS_INJECT_TIME, request);
    gbinder_local_request_unref(request);

    return call(client, GNSS_START, NULL);
}

static gboolean on_quit(gpointer data)
{
    (void)data;
    g_main_loop_quit(loop);
    return G_SOURCE_CONTINUE;
}

static gboolean on_stdin(gint fd, GIOCondition condition, gpointer data)
{
    char buffer[64];
    (void)condition;
    (void)data;
    if (read(fd, buffer, sizeof(buffer)) > 0)
        return G_SOURCE_CONTINUE;
    g_main_loop_quit(loop);
    return G_SOURCE_REMOVE;
}

static void on_hal_death(GBinderRemoteObject *object, void *data)
{
    (void)object;
    (void)data;
    exit_code = 3;
    g_main_loop_quit(loop);
}

int main(void)
{
    int status = 0;
    GBinderServiceManager *sm = gbinder_servicemanager_new("/dev/hwbinder");
    GBinderRemoteObject *remote = NULL;
    GBinderLocalObject *callback;
    GBinderClient *client;

    loop = g_main_loop_new(NULL, FALSE);
    g_unix_signal_add(SIGTERM, on_quit, NULL);
    g_unix_signal_add(SIGINT, on_quit, NULL);
    g_unix_fd_add(STDIN_FILENO, G_IO_IN | G_IO_HUP | G_IO_ERR, on_stdin, NULL);

    if (sm && gbinder_servicemanager_wait(sm, 5000)) {
        for (int i = 0; i < HAL_WAIT_STEPS && !remote; i++) {
            if (i)
                g_usleep(250 * 1000);
            remote = gbinder_servicemanager_get_service_sync(sm, GNSS_IFACE "/default", &status);
        }
    }
    if (!remote) {
        fprintf(stderr, "bolide-gnss: no GNSS HAL (status %d)\n", status);
        return 2;
    }
    gbinder_remote_object_ref(remote);
    gbinder_remote_object_add_death_handler(remote, on_hal_death, NULL);
    client = gbinder_client_new(remote, GNSS_IFACE);
    callback = gbinder_servicemanager_new_local_object(sm, GNSS_CALLBACK_IFACE, on_callback, NULL);

    if (start_session(client, callback)) {
        g_main_loop_run(loop);
    } else {
        fprintf(stderr, "bolide-gnss: the GNSS HAL refused to start\n");
        exit_code = 3;
    }
    if (!gbinder_remote_object_is_dead(remote)) {
        call(client, GNSS_STOP, NULL);
        call(client, GNSS_CLEANUP, NULL);
    }
    return exit_code;
}
