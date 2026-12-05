/* gtk-pipe - a small two-way RTP audio/video link over UDP. */
#include <gtk/gtk.h>
#include <gst/gst.h>
#include <gio/gio.h>
#include <stdlib.h>
#include <string.h>
#include "secure.h"

#define DEFAULT_VIDEO_PORT 5000
#define DEFAULT_AUDIO_PORT 5002
#define DEFAULT_TEXT_PORT 5004
#define MAX_TEXT_BYTES 1024
#define DEFAULT_RTP_MTU 1400
#define MIN_RTP_MTU 28
#define TEXT_PREFIX "GTKPIPE/1 TEXT "
#define PING_MESSAGE "GTKPIPE/1 PING"
#define PONG_MESSAGE "GTKPIPE/1 PONG"
#define STREAM_STARTED_MESSAGE "GTKPIPE/1 STREAM_STARTED"
#define STREAM_END_MESSAGE "GTKPIPE/1 STREAM_END"
#define INCOMING_STREAM_TEXT "Incoming Stream, press 'Start' to activate"
#define REMOTE_DISCONNECTED_TEXT "remote disconnected"
#define HEARTBEAT_SECONDS 2
#define REACHABLE_TIMEOUT_SECONDS 6
#define REMOTE_DISCONNECTED_SECONDS 10

typedef struct {
    gint width;
    gint height;
    gint fps_n;
    gint fps_d;
} VideoMode;

typedef struct {
    Secure *secure;
    const char *secure_config, *hsmproxy_binary;
    gboolean secure_mode, secure_ready;
    guint secure_payload;
    GtkWidget *window;
    GtkWidget *peer_entry;
    GtkWidget *peer_indicator;
    GtkWidget *button;
    GtkWidget *status;
    GtkWidget *video_box;
    GtkWidget *incoming_stream_label;
    GtkWidget *video_widget;
    GtkWidget *local_video_widget;
    GtkWidget *local_preview_frame;
    GtkWidget *video_settings_label;
    GtkWidget *text_view;
    GtkWidget *text_entry;
    GtkWidget *send_button;
    GstElement *pipeline;
    GstElement *capture_caps;
    GstElement *vp8_encoder;
    GstElement *opus_encoder;
    GstElement *notification_player;
    guint bus_watch;
    GSocket *text_socket;
    GSource *text_source;
    guint heartbeat_timer;
    guint stream_notice_timer;
    gchar *text_peer;
    gint64 last_peer_seen;
    guint video_port;
    guint audio_port;
    guint text_port;
    guint rtp_mtu;
    gchar *bind_address;
    GArray *video_modes;
    gchar *video_source;
    gchar *site_name;
    gchar *notification_sound;
    guint quality_index;
    gboolean enable_controls;
    gboolean echo_cancellation;
} App;

#define MAX_QUALITY_OPTIONS 4
#define MIN_VP8_BITRATE 100000
#define MAX_VP8_BITRATE 2000000
#define MIN_OPUS_BITRATE 8000
#define MAX_OPUS_BITRATE 64000

static void close_text_channel(App *app);
static void stop_stream(App *app);

static void set_peer_reachable(App *app, gboolean reachable)
{
    const char *color = reachable ? "#2ecc71" : "#808080";
    const char *tip = reachable ? "GTK Pipe peer reachable"
                                : "Waiting for GTK Pipe peer response";
    gchar *markup = g_strdup_printf("<span foreground=\"%s\" size=\"large\">●</span>",
                                    color);
    gtk_label_set_markup(GTK_LABEL(app->peer_indicator), markup);
    gtk_widget_set_tooltip_text(app->peer_indicator, tip);
    g_free(markup);
}

static void set_status(App *app, const char *text)
{
    gtk_label_set_text(GTK_LABEL(app->status), text);
    gtk_widget_set_tooltip_text(app->status, text);
}

static void append_message(App *app, const char *who, const char *message)
{
    GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(app->text_view));
    GtkTextIter end;
    GDateTime *now = g_date_time_new_now_local();
    gchar *time = g_date_time_format(now, "%H:%M:%S");
    gchar *line = g_strdup_printf("[%s] %s: %s\n", time, who, message);

    gtk_text_buffer_get_end_iter(buffer, &end);
    gtk_text_buffer_insert(buffer, &end, line, -1);
    gtk_text_buffer_get_end_iter(buffer, &end);
    gtk_text_view_scroll_to_iter(GTK_TEXT_VIEW(app->text_view), &end,
                                 0.0, FALSE, 0.0, 1.0);
    g_free(line);
    g_free(time);
    g_date_time_unref(now);
}

static void play_notification_sound(App *app)
{
    gchar *absolute_path;
    gchar *uri;

    if (!app->notification_sound)
        return;
    absolute_path = g_canonicalize_filename(app->notification_sound, NULL);
    uri = gst_filename_to_uri(absolute_path, NULL);
    g_free(absolute_path);
    if (!uri)
        return;
    if (!app->notification_player)
        app->notification_player = gst_element_factory_make("playbin", NULL);
    if (app->notification_player) {
        gst_element_set_state(app->notification_player, GST_STATE_NULL);
        g_object_set(app->notification_player, "uri", uri, NULL);
        gst_element_set_state(app->notification_player, GST_STATE_PLAYING);
    }
    g_free(uri);
}

static void set_incoming_stream_notice(App *app, gboolean visible)
{
    gboolean was_visible = gtk_widget_get_visible(app->incoming_stream_label);

    if (visible) {
        gtk_widget_show(app->incoming_stream_label);
        if (!was_visible)
            play_notification_sound(app);
    } else {
        gtk_widget_hide(app->incoming_stream_label);
    }
}

static gboolean hide_stream_notice(gpointer data)
{
    App *app = data;

    app->stream_notice_timer = 0;
    set_incoming_stream_notice(app, FALSE);
    return G_SOURCE_REMOVE;
}

static void show_remote_disconnected_notice(App *app)
{
    if (app->stream_notice_timer)
        g_source_remove(app->stream_notice_timer);
    gtk_label_set_markup(GTK_LABEL(app->incoming_stream_label),
        "<span foreground=\"red\" size=\"large\">"
        REMOTE_DISCONNECTED_TEXT "</span>");
    gtk_widget_show(app->incoming_stream_label);
    app->stream_notice_timer = g_timeout_add_seconds(
        REMOTE_DISCONNECTED_SECONDS, hide_stream_notice, app);
}

static void clear_stream_notice(App *app)
{
    if (app->stream_notice_timer) {
        g_source_remove(app->stream_notice_timer);
        app->stream_notice_timer = 0;
    }
    set_incoming_stream_notice(app, FALSE);
}

static gboolean receive_text(GSocket *socket, GIOCondition condition,
                             gpointer data)
{
    App *app = data;
    gchar buffer[MAX_TEXT_BYTES + sizeof(TEXT_PREFIX) + 1];
    GError *error = NULL;
    gssize length;
    (void)condition;

    /* Read even on G_IO_ERR. A connected UDP socket reports an ICMP port
     * unreachable as a pending receive error; returning without consuming it
     * leaves the source continuously ready and spins the GTK main loop. */
    length = g_socket_receive(socket, buffer, MAX_TEXT_BYTES, NULL, &error);
    if (length < 0) {
        if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK) &&
            !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CONNECTION_REFUSED))
            g_printerr("Text receive error: %s\n", error->message);
        g_clear_error(&error);
        return G_SOURCE_CONTINUE;
    }
    if (length == 0)
        return G_SOURCE_CONTINUE;
    buffer[length] = '\0';

    if (!g_strcmp0(buffer, PING_MESSAGE)) {
        g_socket_send(socket, PONG_MESSAGE, strlen(PONG_MESSAGE), NULL, NULL);
        app->last_peer_seen = g_get_monotonic_time();
        set_peer_reachable(app, TRUE);
        return G_SOURCE_CONTINUE;
    }
    if (!g_strcmp0(buffer, PONG_MESSAGE)) {
        app->last_peer_seen = g_get_monotonic_time();
        set_peer_reachable(app, TRUE);
        return G_SOURCE_CONTINUE;
    }
    if (!g_strcmp0(buffer, STREAM_STARTED_MESSAGE)) {
        app->last_peer_seen = g_get_monotonic_time();
        set_peer_reachable(app, TRUE);
        if (!app->pipeline) {
            clear_stream_notice(app);
            gtk_label_set_markup(GTK_LABEL(app->incoming_stream_label),
                "<span foreground=\"red\" size=\"large\">"
                INCOMING_STREAM_TEXT "</span>");
            set_incoming_stream_notice(app, TRUE);
        }
        return G_SOURCE_CONTINUE;
    }
    if (!g_strcmp0(buffer, STREAM_END_MESSAGE)) {
        app->last_peer_seen = g_get_monotonic_time();
        set_peer_reachable(app, TRUE);
        stop_stream(app);
        show_remote_disconnected_notice(app);
        return G_SOURCE_CONTINUE;
    }

    const gchar *message = g_str_has_prefix(buffer, TEXT_PREFIX)
                         ? buffer + strlen(TEXT_PREFIX) : buffer;
    gsize message_length = length - (message - buffer);
    if (message_length == 0 || message_length > MAX_TEXT_BYTES ||
        memchr(message, '\0', message_length) ||
        !g_utf8_validate(message, message_length, NULL)) {
        g_printerr("Ignored a non-UTF-8 text datagram\n");
        return G_SOURCE_CONTINUE;
    }
    app->last_peer_seen = g_get_monotonic_time();
    set_peer_reachable(app, TRUE);
    append_message(app, "Peer", message);
    return G_SOURCE_CONTINUE;
}

static gboolean start_text_channel(App *app, const char *peer, GError **error)
{
    GInetAddress *address = g_inet_address_new_from_string(peer);
    GInetAddress *local_address = app->bind_address
        ? g_inet_address_new_from_string(app->bind_address)
        : g_inet_address_new_any(g_inet_address_get_family(address));
    GSocketAddress *local;
    GSocketAddress *remote;
    GSocketFamily family = g_inet_address_get_family(address);

    if (g_inet_address_get_family(local_address) != family) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "Bind and peer addresses use different address families");
        g_object_unref(local_address);
        g_object_unref(address);
        return FALSE;
    }

    app->text_socket = g_socket_new(family, G_SOCKET_TYPE_DATAGRAM,
                                    G_SOCKET_PROTOCOL_UDP, error);
    local = g_inet_socket_address_new(local_address, app->text_port);
    remote = g_inet_socket_address_new(address, app->text_port);
    g_object_unref(local_address);
    g_object_unref(address);

    if (!app->text_socket ||
        !g_socket_bind(app->text_socket, local, !app->secure_mode, error) ||
        !g_socket_connect(app->text_socket, remote, NULL, error)) {
        g_clear_object(&app->text_socket);
        g_object_unref(local);
        g_object_unref(remote);
        return FALSE;
    }
    g_object_unref(local);
    g_object_unref(remote);

    app->text_source = g_socket_create_source(app->text_socket, G_IO_IN, NULL);
    g_source_set_callback(app->text_source, G_SOURCE_FUNC(receive_text), app, NULL);
    g_source_attach(app->text_source, NULL);
    app->text_peer = g_strdup(peer);
    gtk_widget_set_sensitive(app->text_entry, TRUE);
    gtk_widget_set_sensitive(app->send_button, TRUE);
    return TRUE;
}

static void close_text_channel(App *app)
{
    if (app->text_source) {
        g_source_destroy(app->text_source);
        g_source_unref(app->text_source);
        app->text_source = NULL;
    }
    g_clear_object(&app->text_socket);
    g_clear_pointer(&app->text_peer, g_free);
    app->last_peer_seen = 0;
    set_peer_reachable(app, FALSE);
    gtk_widget_set_sensitive(app->text_entry, FALSE);
    gtk_widget_set_sensitive(app->send_button, FALSE);
}

static gboolean refresh_text_channel(App *app)
{
    if (app->secure_mode && !app->secure_ready) {
        close_text_channel(app);
        return FALSE;
    }
    const char *peer = gtk_entry_get_text(GTK_ENTRY(app->peer_entry));
    GInetAddress *address;
    GError *error = NULL;

    if (app->text_socket && !g_strcmp0(peer, app->text_peer))
        return TRUE;

    close_text_channel(app);
    address = g_inet_address_new_from_string(peer);
    if (!address)
        return FALSE;
    g_object_unref(address);

    if (!start_text_channel(app, peer, &error)) {
        g_printerr("Could not open text channel: %s\n", error->message);
        if (app->secure_mode) set_status(app, error ? error->message : "Local text channel unavailable");
        g_clear_error(&error);
        return FALSE;
    }
    return TRUE;
}

static gboolean heartbeat_text_channel(gpointer data)
{
    App *app = data;
    gint64 now = g_get_monotonic_time();

    if (!refresh_text_channel(app))
        return G_SOURCE_CONTINUE;
    if (app->last_peer_seen == 0 ||
        now - app->last_peer_seen > REACHABLE_TIMEOUT_SECONDS * G_USEC_PER_SEC)
        set_peer_reachable(app, FALSE);
    if (g_socket_send(app->text_socket, PING_MESSAGE, strlen(PING_MESSAGE),
                      NULL, NULL) < 0)
        set_peer_reachable(app, FALSE);
    return G_SOURCE_CONTINUE;
}

static void stop_stream(App *app)
{
    if (app->bus_watch) {
        g_source_remove(app->bus_watch);
        app->bus_watch = 0;
    }
    if (app->pipeline) {
        gst_element_set_state(app->pipeline, GST_STATE_NULL);
        g_clear_pointer(&app->capture_caps, gst_object_unref);
        g_clear_pointer(&app->vp8_encoder, gst_object_unref);
        g_clear_pointer(&app->opus_encoder, gst_object_unref);
        gst_object_unref(app->pipeline);
        app->pipeline = NULL;
    }
    if (app->video_widget) {
        gtk_container_remove(GTK_CONTAINER(app->video_box), app->video_widget);
        app->video_widget = NULL;
    }
    if (app->local_preview_frame) {
        gtk_container_remove(GTK_CONTAINER(app->video_box),
                             app->local_preview_frame);
        app->local_preview_frame = NULL;
        app->local_video_widget = NULL;
    }
    gtk_button_set_label(GTK_BUTTON(app->button), "Start stream");
    gtk_widget_set_sensitive(app->peer_entry, !app->secure_mode);
    set_status(app, app->text_socket ? "Media stopped; text channel active"
                                     : "Media stopped");
}

static void stop_stream_and_notify(App *app)
{
    gboolean was_streaming = app->pipeline != NULL;

    if (was_streaming && refresh_text_channel(app))
        g_socket_send(app->text_socket, STREAM_END_MESSAGE,
                      strlen(STREAM_END_MESSAGE), NULL, NULL);
    stop_stream(app);
}

static gboolean bus_message(GstBus *bus, GstMessage *message, gpointer data)
{
    App *app = data;
    (void)bus;

    if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
        GError *error = NULL;
        gchar *debug = NULL;
        gst_message_parse_error(message, &error, &debug);
        g_printerr("GStreamer error from %s: %s\n",
                   GST_OBJECT_NAME(message->src), error->message);
        if (debug)
            g_printerr("Debug details: %s\n", debug);
        gchar *message_text = g_strdup(error->message);
        g_clear_error(&error);
        g_free(debug);
        stop_stream_and_notify(app);
        set_status(app, message_text);
        g_free(message_text);
    }
    return G_SOURCE_CONTINUE;
}

static gint compare_video_modes(gconstpointer a, gconstpointer b)
{
    const VideoMode *ma = a;
    const VideoMode *mb = b;
    gint64 area_a = (gint64)ma->width * ma->height;
    gint64 area_b = (gint64)mb->width * mb->height;
    gint64 rate_a = (gint64)ma->fps_n * mb->fps_d;
    gint64 rate_b = (gint64)mb->fps_n * ma->fps_d;

    if (area_a != area_b)
        return area_a < area_b ? -1 : 1;
    if (rate_a != rate_b)
        return rate_a < rate_b ? -1 : 1;
    return 0;
}

static void add_video_mode(GArray *modes, gint width, gint height,
                           gint fps_n, gint fps_d)
{
    VideoMode mode = { width, height, fps_n, fps_d };

    if (width <= 0 || height <= 0 || fps_n <= 0 || fps_d <= 0)
        return;
    for (guint i = 0; i < modes->len; i++) {
        VideoMode *old = &g_array_index(modes, VideoMode, i);
        if (old->width == width && old->height == height &&
            (gint64)old->fps_n * fps_d == (gint64)fps_n * old->fps_d)
            return;
    }
    g_array_append_val(modes, mode);
}

static void add_framerates(GArray *modes, gint width, gint height,
                           const GValue *value)
{
    if (GST_VALUE_HOLDS_FRACTION(value)) {
        add_video_mode(modes, width, height,
                       gst_value_get_fraction_numerator(value),
                       gst_value_get_fraction_denominator(value));
    } else if (GST_VALUE_HOLDS_LIST(value)) {
        for (guint i = 0; i < gst_value_list_get_size(value); i++)
            add_framerates(modes, width, height,
                           gst_value_list_get_value(value, i));
    } else if (GST_VALUE_HOLDS_FRACTION_RANGE(value)) {
        add_framerates(modes, width, height,
                       gst_value_get_fraction_range_min(value));
        add_framerates(modes, width, height,
                       gst_value_get_fraction_range_max(value));
    }
}

static gboolean discover_video_modes(App *app)
{
    GstDeviceMonitor *monitor = gst_device_monitor_new();
    GstCaps *filter = gst_caps_from_string("video/x-raw");
    GList *devices;
    GArray *all = g_array_new(FALSE, FALSE, sizeof(VideoMode));

    gst_device_monitor_add_filter(monitor, "Video/Source", filter);
    gst_caps_unref(filter);
    if (!gst_device_monitor_start(monitor)) {
        gst_object_unref(monitor);
        g_array_unref(all);
        return FALSE;
    }
    devices = gst_device_monitor_get_devices(monitor);
    for (GList *item = devices; item && !app->video_source; item = item->next) {
        GstDevice *device = item->data;
        GstCaps *caps = gst_device_get_caps(device);
        GstElement *source = gst_device_create_element(device, NULL);
        const gchar *factory_name = source && gst_element_get_factory(source)
                                  ? gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(
                                        gst_element_get_factory(source)))
                                  : NULL;
        for (guint i = 0; i < gst_caps_get_size(caps); i++) {
            const GstStructure *s = gst_caps_get_structure(caps, i);
            gint width, height;
            const GValue *framerate;

            if (g_strcmp0(gst_structure_get_name(s), "video/x-raw") ||
                !gst_structure_get_int(s, "width", &width) ||
                !gst_structure_get_int(s, "height", &height))
                continue;
            framerate = gst_structure_get_value(s, "framerate");
            if (framerate)
                add_framerates(all, width, height, framerate);
        }
        if (all->len && !g_strcmp0(factory_name, "v4l2src")) {
            gchar *path = NULL;
            g_object_get(source, "device", &path, NULL);
            if (path) {
                gchar *escaped = g_strescape(path, NULL);
                app->video_source = g_strdup_printf(
                    "v4l2src device=\"%s\"", escaped);
                g_free(escaped);
                g_free(path);
            }
        } else if (all->len && !g_strcmp0(factory_name, "libcamerasrc")) {
            gchar *camera_name = NULL;
            g_object_get(source, "camera-name", &camera_name, NULL);
            if (camera_name) {
                gchar *escaped = g_strescape(camera_name, NULL);
                app->video_source = g_strdup_printf(
                    "libcamerasrc camera-name=\"%s\"", escaped);
                g_free(escaped);
                g_free(camera_name);
            } else {
                app->video_source = g_strdup("libcamerasrc");
            }
        }
        if (source)
            gst_object_unref(source);
        gst_caps_unref(caps);
    }
    g_list_free_full(devices, gst_object_unref);
    gst_device_monitor_stop(monitor);
    gst_object_unref(monitor);

    if (!all->len || !app->video_source) {
        g_array_unref(all);
        return FALSE;
    }
    g_array_sort(all, compare_video_modes);
    app->video_modes = g_array_new(FALSE, FALSE, sizeof(VideoMode));
    if (all->len <= MAX_QUALITY_OPTIONS) {
        g_array_append_vals(app->video_modes, all->data, all->len);
    } else {
        guint picks[] = { 0, 1, all->len - 2, all->len - 1 };
        for (guint i = 0; i < G_N_ELEMENTS(picks); i++) {
            VideoMode mode = g_array_index(all, VideoMode, picks[i]);
            g_array_append_val(app->video_modes, mode);
        }
    }
    g_array_unref(all);
    app->quality_index = (app->video_modes->len - 1) / 2;
    return TRUE;
}

static guint opus_bitrate(const App *app)
{
    if (app->video_modes->len < 2)
        return MIN_OPUS_BITRATE;
    return MIN_OPUS_BITRATE +
        (MAX_OPUS_BITRATE - MIN_OPUS_BITRATE) * app->quality_index /
        (app->video_modes->len - 1);
}

static guint vp8_bitrate(const App *app)
{
    if (app->video_modes->len < 2)
        return MIN_VP8_BITRATE;
    return MIN_VP8_BITRATE +
        (MAX_VP8_BITRATE - MIN_VP8_BITRATE) * app->quality_index /
        (app->video_modes->len - 1);
}

static gchar *make_pipeline(const App *app, const char *peer)
{
    const VideoMode *mode = &g_array_index(app->video_modes, VideoMode,
                                           app->quality_index);
    const gchar *capture_dsp = app->echo_cancellation
        ? "webrtcdsp probe=echo_probe echo-cancel=true gain-control=false "
          "noise-suppression=true high-pass-filter=true ! "
        : "";
    const gchar *playback_probe = app->echo_cancellation
        ? "webrtcechoprobe name=echo_probe ! "
        : "";
    gchar *escaped_site_name = g_strescape(app->site_name, NULL);
    gchar *escaped_bind_address = app->bind_address
        ? g_strescape(app->bind_address, NULL) : NULL;
    gchar *receiver_address = escaped_bind_address
        ? g_strdup_printf("%saddress=\"%s\" ", app->secure_mode ? "reuse=false " : "", escaped_bind_address)
        : g_strdup("");
    /* Let video render even while the audio sink is waiting for its first packet. */
    gchar *pipeline = g_strdup_printf(
        "%s ! capsfilter name=capture_caps "
        "caps=\"video/x-raw,width=%d,height=%d,framerate=%d/%d\" ! "
        "videoconvert ! tee name=camera_tee "
        "camera_tee. ! queue ! "
        "clockoverlay time-format=\"%%H:%%M:%%S %%d.%%m.%%Y %s\" "
        "halignment=left valignment=bottom shaded-background=true ! "
        "vp8enc name=vp8_encoder deadline=1 cpu-used=8 target-bitrate=%u "
        "keyframe-max-dist=30 "
        "! rtpvp8pay name=video_pay pt=96 mtu=%u ! udpsink host=\"%s\" port=%u sync=false async=false "
        "camera_tee. ! queue leaky=downstream max-size-buffers=1 ! videoscale ! "
        "video/x-raw,width=160,height=120 ! videoconvert ! "
        "gtksink name=local_preview sync=false async=false qos=false "
        "autoaudiosrc ! audioconvert ! audioresample ! "
        "audio/x-raw,format=S16LE,rate=48000,channels=1 ! %squeue ! "
        "opusenc name=opus_encoder bitrate=%u inband-fec=true ! rtpopuspay pt=97 ! "
        "udpsink host=\"%s\" port=%u sync=false async=false "
        "udpsrc %sport=%u caps=\"application/x-rtp,media=video,clock-rate=90000,"
        "encoding-name=VP8,payload=96\" ! rtpjitterbuffer latency=120 "
        "drop-on-latency=true ! rtpvp8depay ! vp8dec ! videoconvert ! "
        "gtksink name=remote_video sync=false async=false "
        "udpsrc %sport=%u caps=\"application/x-rtp,media=audio,clock-rate=48000,"
        "encoding-name=OPUS,payload=97\" ! rtpjitterbuffer latency=120 "
        "drop-on-latency=true ! rtpopusdepay ! opusdec plc=true ! "
        "audioconvert ! audioresample ! "
        "audio/x-raw,format=S16LE,rate=48000 ! %sautoaudiosink sync=false",
        app->video_source, mode->width, mode->height, mode->fps_n, mode->fps_d,
        escaped_site_name, vp8_bitrate(app), app->rtp_mtu, peer, app->video_port,
        capture_dsp,
        opus_bitrate(app),
        peer, app->audio_port,
        receiver_address, app->video_port,
        receiver_address, app->audio_port, playback_probe);
    g_free(receiver_address);
    g_free(escaped_bind_address);
    g_free(escaped_site_name);
    return pipeline;
}

static void update_video_settings(App *app)
{
    const VideoMode *mode = &g_array_index(app->video_modes, VideoMode,
                                           app->quality_index);
    gchar *label = g_strdup_printf(
        "Resolution: %d×%d    FPS: %.2f    Opus: %u kbit/s",
        mode->width, mode->height, (gdouble)mode->fps_n / mode->fps_d,
        opus_bitrate(app) / 1000);
    if (app->video_settings_label)
        gtk_label_set_text(GTK_LABEL(app->video_settings_label), label);
    g_free(label);

    if (app->capture_caps) {
        GstCaps *caps = gst_caps_new_simple("video/x-raw",
            "width", G_TYPE_INT, mode->width,
            "height", G_TYPE_INT, mode->height,
            "framerate", GST_TYPE_FRACTION, mode->fps_n, mode->fps_d,
            NULL);
        g_object_set(app->capture_caps, "caps", caps, NULL);
        gst_caps_unref(caps);
    }
    if (app->opus_encoder)
        g_object_set(app->opus_encoder, "bitrate", opus_bitrate(app), NULL);
    if (app->vp8_encoder)
        g_object_set(app->vp8_encoder, "target-bitrate", vp8_bitrate(app), NULL);
}

static void quality_changed(GtkRange *range, gpointer data)
{
    App *app = data;
    app->quality_index = (guint)gtk_range_get_value(range);
    update_video_settings(app);
}

static GtkWidget *make_vertical_control(const char *title, guint maximum,
                                        guint selected, GCallback callback,
                                        App *app)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    GtkWidget *label = gtk_label_new(title);
    GtkWidget *scale = gtk_scale_new_with_range(GTK_ORIENTATION_VERTICAL,
                                                0, maximum, 1);
    gtk_range_set_inverted(GTK_RANGE(scale), TRUE);
    gtk_range_set_value(GTK_RANGE(scale), selected);
    gtk_scale_set_draw_value(GTK_SCALE(scale), FALSE);
    gtk_range_set_round_digits(GTK_RANGE(scale), 0);
    gtk_widget_set_vexpand(scale, TRUE);
    gtk_widget_set_tooltip_text(scale, title);
    g_signal_connect(scale, "value-changed", callback, app);
    gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), scale, TRUE, TRUE, 0);
    return box;
}

static gboolean start_stream(App *app)
{
    if ((app->secure_mode && !app->secure_ready) || !app->video_source) {
        set_status(app, !app->video_source ? "No camera available; text remains usable" : "Connect the secure tunnel first");
        return FALSE;
    }
    const char *peer = gtk_entry_get_text(GTK_ENTRY(app->peer_entry));
    GInetAddress *address = g_inet_address_new_from_string(peer);
    GError *error = NULL;
    gchar *description;
    GstElement *sink;
    GstElement *local_sink;
    GstBus *bus;

    clear_stream_notice(app);

    if (!address) {
        set_status(app, "Enter a numeric IPv4 or IPv6 peer address");
        return FALSE;
    }
    g_object_unref(address);

    description = make_pipeline(app, peer);
    app->pipeline = gst_parse_launch(description, &error);
    g_free(description);
    if (!app->pipeline) {
        set_status(app, error ? error->message : "Could not create pipeline");
        g_clear_error(&error);
        return FALSE;
    }
    if (error) {
        gchar *message_text = g_strdup(error->message);
        g_clear_error(&error);
        stop_stream(app);
        set_status(app, message_text);
        g_free(message_text);
        return FALSE;
    }

    app->capture_caps = gst_bin_get_by_name(GST_BIN(app->pipeline),
                                             "capture_caps");
    app->vp8_encoder = gst_bin_get_by_name(GST_BIN(app->pipeline),
                                            "vp8_encoder");
    app->opus_encoder = gst_bin_get_by_name(GST_BIN(app->pipeline),
                                             "opus_encoder");

    sink = gst_bin_get_by_name(GST_BIN(app->pipeline), "remote_video");
    if (!sink) {
        set_status(app, "GStreamer gtksink is unavailable");
        stop_stream(app);
        return FALSE;
    }
    g_object_get(sink, "widget", &app->video_widget, NULL);
    gst_object_unref(sink);
    gtk_container_add(GTK_CONTAINER(app->video_box), app->video_widget);
    gtk_widget_show(app->video_widget);
    g_object_unref(app->video_widget); /* The container now owns the widget. */

    local_sink = gst_bin_get_by_name(GST_BIN(app->pipeline), "local_preview");
    if (!local_sink) {
        stop_stream(app);
        set_status(app, "GStreamer local preview sink is unavailable");
        return FALSE;
    }
    g_object_get(local_sink, "widget", &app->local_video_widget, NULL);
    gst_object_unref(local_sink);
    app->local_preview_frame = gtk_frame_new(NULL);
    gtk_frame_set_shadow_type(GTK_FRAME(app->local_preview_frame), GTK_SHADOW_IN);
    gtk_widget_set_halign(app->local_preview_frame, GTK_ALIGN_END);
    gtk_widget_set_valign(app->local_preview_frame, GTK_ALIGN_START);
    gtk_widget_set_margin_top(app->local_preview_frame, 8);
    gtk_widget_set_margin_end(app->local_preview_frame, 8);
    gtk_container_add(GTK_CONTAINER(app->local_preview_frame),
                      app->local_video_widget);
    gtk_overlay_add_overlay(GTK_OVERLAY(app->video_box),
                            app->local_preview_frame);
    gtk_widget_show_all(app->local_preview_frame);
    g_object_unref(app->local_video_widget);

    bus = gst_element_get_bus(app->pipeline);
    app->bus_watch = gst_bus_add_watch(bus, bus_message, app);
    gst_object_unref(bus);

    /* A stalled audio device clock would also stop camera and UDP timestamps. */
    GstClock *clock = gst_system_clock_obtain();
    gst_pipeline_use_clock(GST_PIPELINE(app->pipeline), clock);
    gst_object_unref(clock);

    if (gst_element_set_state(app->pipeline, GST_STATE_PLAYING) ==
        GST_STATE_CHANGE_FAILURE) {
        stop_stream(app);
        set_status(app, "Could not start the media devices");
        return FALSE;
    }

    gtk_button_set_label(GTK_BUTTON(app->button), "Stop stream");
    gtk_widget_set_sensitive(app->peer_entry, FALSE);
    clear_stream_notice(app);
    if (refresh_text_channel(app))
        g_socket_send(app->text_socket, STREAM_STARTED_MESSAGE,
                      strlen(STREAM_STARTED_MESSAGE), NULL, NULL);
    gtk_widget_grab_focus(app->text_entry);
    gchar *status = g_strdup_printf(
        "Streaming with %s (video %u, audio %u, text %u UDP)",
        peer, app->video_port, app->audio_port, app->text_port);
    set_status(app, status);
    g_free(status);
    return TRUE;
}

static void send_text(GtkWidget *widget, gpointer data)
{
    App *app = data;
    const gchar *message = gtk_entry_get_text(GTK_ENTRY(app->text_entry));
    gsize length = strlen(message);
    GError *error = NULL;
    gssize sent;
    gchar *datagram;
    gsize datagram_length;
    (void)widget;

    if (length == 0)
        return;
    if (length > MAX_TEXT_BYTES) {
        set_status(app, "Text messages are limited to 1024 UTF-8 bytes");
        return;
    }
    if (!refresh_text_channel(app)) {
        set_status(app, "Enter a valid peer address for text messaging");
        return;
    }
    datagram = g_strconcat(TEXT_PREFIX, message, NULL);
    datagram_length = strlen(datagram);
    if (app->secure_mode && datagram_length > app->secure_payload) {
        set_status(app, "Message exceeds this tunnel’s payload limit; shorten the message");
        g_free(datagram);
        return;
    }
    sent = g_socket_send(app->text_socket, datagram, datagram_length, NULL, &error);
    g_free(datagram);
    if (sent != (gssize)datagram_length) {
        set_status(app, error ? error->message : "Text message was not sent");
        g_clear_error(&error);
        return;
    }
    append_message(app, "Me", message);
    gtk_entry_set_text(GTK_ENTRY(app->text_entry), "");
}

static void button_clicked(GtkButton *button, gpointer data)
{
    App *app = data;
    (void)button;
    if (app->pipeline)
        stop_stream_and_notify(app);
    else
        start_stream(app);
}

static void window_destroy(GtkWidget *widget, gpointer data)
{
    App *app = data;
    (void)widget;
    stop_stream_and_notify(app);
    clear_stream_notice(app);
    if (app->heartbeat_timer) {
        g_source_remove(app->heartbeat_timer);
        app->heartbeat_timer = 0;
    }
    close_text_channel(app);
    if (app->notification_player) {
        gst_element_set_state(app->notification_player, GST_STATE_NULL);
        gst_object_unref(app->notification_player);
        app->notification_player = NULL;
    }
    secure_free(app->secure); app->secure = NULL;
    gtk_main_quit();
}

static gboolean parse_port(const char *text, guint *port)
{
    char *end = NULL;
    unsigned long value = strtoul(text, &end, 10);
    if (!*text || !end || *end || value < 1 || value > 65535)
        return FALSE;
    *port = (guint)value;
    return TRUE;
}

static gboolean parse_rtp_mtu(const char *text, guint *mtu)
{
    char *end = NULL;
    unsigned long value = strtoul(text, &end, 10);
    if (!*text || !end || *end || value < MIN_RTP_MTU ||
        value > G_MAXUINT)
        return FALSE;
    *mtu = (guint)value;
    return TRUE;
}

static void secure_changed(gpointer data, const SecureStatus *status)
{
    App *app = data;
    gboolean ready = status->state == SEC_ESTABLISHED;
    app->secure_ready = ready;
    if (ready) {
        gboolean ports_changed = app->video_port != status->ports[0] ||
            app->audio_port != status->ports[1] || app->text_port != status->ports[2];
        if (ports_changed) { stop_stream(app); close_text_channel(app); }
        app->video_port = status->ports[0]; app->audio_port = status->ports[1];
        app->text_port = status->ports[2];
        app->secure_payload = status->mtu;
        app->rtp_mtu = status->mtu;
        if (app->pipeline) {
            GstElement *pay = gst_bin_get_by_name(GST_BIN(app->pipeline), "video_pay");
            if (pay) { g_object_set(pay, "mtu", app->rtp_mtu, NULL); gst_object_unref(pay); }
        }
        refresh_text_channel(app);
    } else {
        /* Stop capture on any loss of forwarding. Reconnection never turns the
         * camera/microphone on without a new Start action. */
        if (app->pipeline) stop_stream(app);
        close_text_channel(app);
        clear_stream_notice(app);
    }
    gtk_widget_set_sensitive(app->button, ready && app->video_source != NULL);
    gtk_widget_set_sensitive(app->peer_entry, FALSE);
}

static void build_ui(App *app, const char *peer)
{
    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *label = gtk_label_new("Peer address:");
    GtkWidget *text_scroll;
    GtkWidget *message_controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *video_area = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *video_column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    GtkWidget *quality_control;

    app->window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app->window), app->secure_mode ? "GTK Pipe — Secure" : "GTK Pipe");
    gtk_window_set_default_size(GTK_WINDOW(app->window), 640, 560);
    gtk_container_set_border_width(GTK_CONTAINER(app->window), 12);
    g_signal_connect(app->window, "destroy", G_CALLBACK(window_destroy), app);

    app->peer_entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(app->peer_entry), peer);
    gtk_entry_set_placeholder_text(GTK_ENTRY(app->peer_entry), "192.0.2.10");
    app->button = gtk_button_new_with_label("Start stream");
    app->peer_indicator = gtk_label_new(NULL);
    set_peer_reachable(app, FALSE);
    g_signal_connect(app->button, "clicked", G_CALLBACK(button_clicked), app);
    if (app->secure_mode) {
        gtk_label_set_text(GTK_LABEL(label), "Peer app:");
        gtk_widget_set_no_show_all(app->peer_entry, TRUE);
        gtk_widget_hide(app->peer_entry);
        gtk_widget_set_sensitive(app->peer_entry, FALSE);
    }
    gtk_box_pack_start(GTK_BOX(controls), label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(controls), app->peer_entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(controls), app->peer_indicator, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(controls), app->button, FALSE, FALSE, 0);

    app->video_box = gtk_overlay_new();
    gtk_widget_set_hexpand(app->video_box, TRUE);
    gtk_widget_set_vexpand(app->video_box, TRUE);
    app->incoming_stream_label = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(app->incoming_stream_label),
        "<span foreground=\"red\" size=\"large\">"
        INCOMING_STREAM_TEXT "</span>");
    gtk_widget_set_halign(app->incoming_stream_label, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(app->incoming_stream_label, GTK_ALIGN_START);
    gtk_widget_set_margin_top(app->incoming_stream_label, 10);
    gtk_widget_set_no_show_all(app->incoming_stream_label, TRUE);
    gtk_overlay_add_overlay(GTK_OVERLAY(app->video_box),
                            app->incoming_stream_label);
    gtk_box_pack_start(GTK_BOX(video_column), app->video_box, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(video_area), video_column, TRUE, TRUE, 0);
    if (app->enable_controls) {
        PangoAttrList *small_attrs = pango_attr_list_new();
        app->video_settings_label = gtk_label_new(NULL);
        pango_attr_list_insert(small_attrs,
                               pango_attr_scale_new(PANGO_SCALE_SMALL));
        gtk_label_set_attributes(GTK_LABEL(app->video_settings_label), small_attrs);
        pango_attr_list_unref(small_attrs);
        gtk_label_set_xalign(GTK_LABEL(app->video_settings_label), 0.5);
        quality_control = make_vertical_control(
            "quality", app->video_modes->len - 1, app->quality_index,
            G_CALLBACK(quality_changed), app);
        gtk_box_pack_start(GTK_BOX(video_column), app->video_settings_label,
                           FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(video_area), quality_control,
                           FALSE, FALSE, 0);
        update_video_settings(app);
    }
    app->text_view = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(app->text_view), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(app->text_view), FALSE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(app->text_view), GTK_WRAP_WORD_CHAR);
    text_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(text_scroll),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(text_scroll, -1, 110);
    gtk_container_add(GTK_CONTAINER(text_scroll), app->text_view);

    app->text_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app->text_entry), "Short message");
    gtk_entry_set_max_length(GTK_ENTRY(app->text_entry), MAX_TEXT_BYTES);
    app->send_button = gtk_button_new_with_label("Send");
    gtk_widget_set_sensitive(app->text_entry, FALSE);
    gtk_widget_set_sensitive(app->send_button, FALSE);
    g_signal_connect(app->send_button, "clicked", G_CALLBACK(send_text), app);
    g_signal_connect(app->text_entry, "activate", G_CALLBACK(send_text), app);
    gtk_box_pack_start(GTK_BOX(message_controls), app->text_entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(message_controls), app->send_button, FALSE, FALSE, 0);
    app->status = gtk_label_new("Media stopped");
    gtk_label_set_xalign(GTK_LABEL(app->status), 0.0);
    gtk_label_set_ellipsize(GTK_LABEL(app->status), PANGO_ELLIPSIZE_END);

    if (app->secure_mode) {
        app->secure = secure_new(GTK_WINDOW(app->window), app->secure_config,
                                 app->hsmproxy_binary, secure_changed, app);
        if (!app->secure) g_error("Cannot protect the PIN entry process from core dumps");
        gtk_box_pack_start(GTK_BOX(root), secure_widget(app->secure), FALSE, FALSE, 0);
        gtk_widget_set_sensitive(app->button, FALSE);
    }
    gtk_box_pack_start(GTK_BOX(root), controls, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(root), video_area, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(root), text_scroll, FALSE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(root), message_controls, FALSE, FALSE, 0);
    GtkWidget *status_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
    if (app->secure)
        gtk_box_pack_start(GTK_BOX(status_row), secure_status_widget(app->secure), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(status_row), app->status, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(root), status_row, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(app->window), root);
    gtk_widget_show_all(app->window);
    if (app->secure) secure_start(app->secure);
    heartbeat_text_channel(app);
    app->heartbeat_timer = g_timeout_add_seconds(HEARTBEAT_SECONDS,
                                                 heartbeat_text_channel, app);
}

int main(int argc, char **argv)
{
    App app = { .video_port = DEFAULT_VIDEO_PORT,
                .audio_port = DEFAULT_AUDIO_PORT,
                .text_port = DEFAULT_TEXT_PORT,
                .rtp_mtu = DEFAULT_RTP_MTU,
                .enable_controls = TRUE,
                .echo_cancellation = TRUE };
    const char *peer = "127.0.0.1";
    gboolean explicit_network = FALSE;
    app.hsmproxy_binary = "hsmproxy";

    app.site_name = g_strdup(g_get_host_name());

    for (int i = 1; i < argc; i++) {
        if (!g_strcmp0(argv[i], "--secure") && !app.secure_mode)
            app.secure_mode = TRUE;
        else if (!g_strcmp0(argv[i], "--ini-file") && i + 1 < argc && !app.secure_config)
            app.secure_config = argv[++i];
        else if (!g_strcmp0(argv[i], "--secure-config") && i + 1 < argc && !app.secure_config) {
            app.secure_mode = TRUE; app.secure_config = argv[++i];
        } else if (!g_strcmp0(argv[i], "--hsmproxy") && i + 1 < argc)
            app.hsmproxy_binary = argv[++i];
        else if (!g_strcmp0(argv[i], "--peer") && i + 1 < argc) {
            explicit_network = TRUE; peer = argv[++i];
        }
        else if (!g_strcmp0(argv[i], "--bind") && i + 1 < argc) {
            explicit_network = TRUE;
            GInetAddress *address = g_inet_address_new_from_string(argv[++i]);
            if (!address) {
                g_printerr("Invalid bind address\n"); return EXIT_FAILURE;
            }
            g_object_unref(address);
            app.bind_address = g_strdup(argv[i]);
        }
        else if (!g_strcmp0(argv[i], "--video-port") && i + 1 < argc) {
            explicit_network = TRUE;
            if (!parse_port(argv[++i], &app.video_port)) {
                g_printerr("Invalid video port\n"); return EXIT_FAILURE;
            }
        } else if (!g_strcmp0(argv[i], "--audio-port") && i + 1 < argc) {
            explicit_network = TRUE;
            if (!parse_port(argv[++i], &app.audio_port)) {
                g_printerr("Invalid audio port\n"); return EXIT_FAILURE;
            }
        } else if (!g_strcmp0(argv[i], "--text-port") && i + 1 < argc) {
            explicit_network = TRUE;
            if (!parse_port(argv[++i], &app.text_port)) {
                g_printerr("Invalid text port\n"); return EXIT_FAILURE;
            }
        } else if (!g_strcmp0(argv[i], "--rtp-mtu") && i + 1 < argc) {
            explicit_network = TRUE;
            if (!parse_rtp_mtu(argv[++i], &app.rtp_mtu)) {
                g_printerr("Invalid RTP MTU (must be between %u and %u bytes)\n",
                           MIN_RTP_MTU, G_MAXUINT);
                return EXIT_FAILURE;
            }
        } else if (!g_strcmp0(argv[i], "--disable-controls")) {
            app.enable_controls = FALSE;
        } else if (!g_strcmp0(argv[i], "--disable-echo-cancellation")) {
            app.echo_cancellation = FALSE;
        } else if (!g_strcmp0(argv[i], "--site-name") && i + 1 < argc) {
            g_free(app.site_name);
            app.site_name = g_strdup(argv[++i]);
        } else if (!g_strcmp0(argv[i], "--notification-sound") &&
                   i + 1 < argc) {
            app.notification_sound = g_strdup(argv[++i]);
        } else if (!g_strcmp0(argv[i], "--help")) {
            g_print("Usage: %s [--peer ADDRESS] [--bind IP] [--video-port PORT] "
                    "[--audio-port PORT] [--text-port PORT] "
                    "[--rtp-mtu BYTES] "
                    "[--site-name NAME] "
                    "[--notification-sound WAV_FILE] "
                    "[--secure [--ini-file FILE] | --secure-config FILE] "
                    "[--hsmproxy EXECUTABLE] "
                    "[--disable-controls] "
                    "[--disable-echo-cancellation]\n", argv[0]);
            return EXIT_SUCCESS;
        } else {
            g_printerr("Unknown or incomplete option: %s\n", argv[i]);
            return EXIT_FAILURE;
        }
    }
    if (app.secure_config && !app.secure_mode) {
        g_printerr("--ini-file requires --secure\n");
        return EXIT_FAILURE;
    }
    if (app.secure_mode && explicit_network) {
        g_printerr("Secure mode obtains addresses, ports and RTP MTU from the backend; omit network overrides\n");
        return EXIT_FAILURE;
    }
    if (app.secure_mode) {
        peer = "127.0.0.2";
        app.bind_address = g_strdup("127.0.0.1");
    }
    if (app.video_port == app.audio_port || app.video_port == app.text_port ||
        app.audio_port == app.text_port) {
        g_printerr("Audio, video, and text ports must be different\n");
        return EXIT_FAILURE;
    }
    if (app.notification_sound &&
        !g_file_test(app.notification_sound, G_FILE_TEST_IS_REGULAR)) {
        g_printerr("Notification sound is not a regular file: %s\n",
                   app.notification_sound);
        return EXIT_FAILURE;
    }

    if (app.secure_mode) {
        g_set_prgname("gtk-pipe-secure");
        g_set_application_name("GTK Pipe Secure");
    }
    gtk_init(&argc, &argv);
    gchar *chosen_config = NULL;
    if (app.secure_mode && !app.secure_config) {
        GtkWidget *chooser = gtk_file_chooser_dialog_new("Select provisioned hsmproxy profile", NULL,
            GTK_FILE_CHOOSER_ACTION_OPEN, "Cancel", GTK_RESPONSE_CANCEL, "Open", GTK_RESPONSE_ACCEPT, NULL);
        gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(chooser), "/etc/hsmproxy");
        if (gtk_dialog_run(GTK_DIALOG(chooser)) == GTK_RESPONSE_ACCEPT)
            chosen_config = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(chooser));
        gtk_widget_destroy(chooser);
        if (!chosen_config) return EXIT_SUCCESS;
        app.secure_config = chosen_config;
    }
    gst_init(&argc, &argv);
    if (app.echo_cancellation) {
        GstElementFactory *dsp = gst_element_factory_find("webrtcdsp");
        GstElementFactory *probe = gst_element_factory_find("webrtcechoprobe");
        if (!dsp || !probe) {
            g_printerr("Echo cancellation requires the GStreamer webrtcdsp "
                       "and webrtcechoprobe elements; use "
                       "--disable-echo-cancellation to run without it\n");
            if (dsp)
                gst_object_unref(dsp);
            if (probe)
                gst_object_unref(probe);
            return EXIT_FAILURE;
        }
        gst_object_unref(dsp);
        gst_object_unref(probe);
    }
    if (!discover_video_modes(&app)) {
        g_printerr("No V4L2 camera with supported raw-video modes was found\n");
        if (!app.secure_mode) return EXIT_FAILURE;
        app.enable_controls = FALSE;
        app.video_modes = g_array_new(FALSE, FALSE, sizeof(VideoMode));
    }
    build_ui(&app, peer);
    gtk_main();
    g_array_unref(app.video_modes);
    g_free(app.video_source);
    g_free(app.site_name);
    g_free(app.notification_sound);
    g_free(app.bind_address);
    g_free(chosen_config);
    return EXIT_SUCCESS;
}
