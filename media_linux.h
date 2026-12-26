typedef struct _GDBusConnection GDBusConnection;
typedef struct _GDBusNodeInfo GDBusNodeInfo;
typedef struct _GDBusInterfaceInfo GDBusInterfaceInfo;
typedef struct _GDBusMethodInvocation GDBusMethodInvocation;
typedef struct _GVariant GVariant;
typedef struct _GVariantType GVariantType;
typedef struct _GError GError;
typedef struct {
    void (*method_call)(GDBusConnection *, const char *, const char *, const char *, const char *, GVariant *, GDBusMethodInvocation *, void *);
    GVariant *(*get_property)(GDBusConnection *, const char *, const char *, const char *, const char *, GError **, void *);
    int (*set_property)(GDBusConnection *, const char *, const char *, const char *, const char *, GVariant *, GError **, void *);
    void *padding[8];
} MediaVTable;

static struct {
    void *gio, *glib, *gobject;
    GDBusConnection *connection;
    GDBusNodeInfo *node;
    unsigned owner, root, player;
    GVariantType *dict_type;
    GDBusConnection *(*bus_get)(int, void *, GError **);
    GDBusNodeInfo *(*node_new)(const char *, GError **);
    GDBusInterfaceInfo *(*node_interface)(GDBusNodeInfo *, const char *);
    void (*node_unref)(GDBusNodeInfo *);
    unsigned (*register_object)(GDBusConnection *, const char *, GDBusInterfaceInfo *, const MediaVTable *, void *, void *, GError **);
    int (*unregister_object)(GDBusConnection *, unsigned);
    unsigned (*own_name)(GDBusConnection *, const char *, int, void *, void *, void *, void *);
    void (*unown_name)(unsigned);
    void (*method_return)(GDBusMethodInvocation *, GVariant *);
    void (*method_error)(GDBusMethodInvocation *, const char *, const char *);
    int (*emit_signal)(GDBusConnection *, const char *, const char *, const char *, const char *, GVariant *, GError **);
    void (*set_exit_on_close)(GDBusConnection *, int);
    int (*is_closed)(GDBusConnection *);
    int (*context_iteration)(void *, int);
    GVariant *(*variant_new)(const char *, ...);
    GVariant *(*variant_string)(const char *);
    GVariant *(*variant_boolean)(int);
    GVariant *(*variant_double)(double);
    GVariant *(*variant_int64)(long long);
    GVariant *(*variant_object_path)(const char *);
    GVariant *(*variant_wrap)(GVariant *);
    GVariant *(*variant_entry)(GVariant *, GVariant *);
    GVariant *(*variant_array)(const GVariantType *, GVariant *const *, size_t);
    GVariant *(*variant_strv)(const char *const *, long);
    int (*utf8_validate)(const char *, long, const char **);
    GVariantType *(*type_new)(const char *);
    void (*type_free)(GVariantType *);
    void (*object_unref)(void *);
} media_bus;

static const char media_path[] = "/org/mpris/MediaPlayer2";
static const char media_player[] = "org.mpris.MediaPlayer2.Player";
static const char media_xml[] =
    "<node><interface name='org.mpris.MediaPlayer2'>"
    "<method name='Raise'/><method name='Quit'/>"
    "<property name='CanQuit' type='b' access='read'/><property name='CanRaise' type='b' access='read'/>"
    "<property name='HasTrackList' type='b' access='read'/><property name='Identity' type='s' access='read'/>"
    "<property name='SupportedUriSchemes' type='as' access='read'/><property name='SupportedMimeTypes' type='as' access='read'/>"
    "</interface><interface name='org.mpris.MediaPlayer2.Player'>"
    "<method name='Next'/><method name='Previous'/><method name='Pause'/><method name='PlayPause'/>"
    "<method name='Stop'/><method name='Play'/>"
    "<property name='PlaybackStatus' type='s' access='read'/><property name='LoopStatus' type='s' access='read'/>"
    "<property name='Rate' type='d' access='read'/><property name='Shuffle' type='b' access='read'/>"
    "<property name='Metadata' type='a{sv}' access='read'/><property name='Volume' type='d' access='read'/>"
    "<property name='Position' type='x' access='read'/><property name='MinimumRate' type='d' access='read'/>"
    "<property name='MaximumRate' type='d' access='read'/><property name='CanGoNext' type='b' access='read'/>"
    "<property name='CanGoPrevious' type='b' access='read'/><property name='CanPlay' type='b' access='read'/>"
    "<property name='CanPause' type='b' access='read'/><property name='CanSeek' type='b' access='read'/>"
    "<property name='CanControl' type='b' access='read'/></interface></node>";

static void media_method(GDBusConnection *connection, const char *sender, const char *path,
                         const char *interface, const char *method, GVariant *parameters,
                         GDBusMethodInvocation *invocation, void *data) {
    (void)connection; (void)sender; (void)path; (void)parameters; (void)data;
    if (strcmp(interface, media_player) != 0) {
        media_bus.method_error(invocation, "org.freedesktop.DBus.Error.NotSupported", "Not supported");
        return;
    }
    if (strcmp(method, "Next") == 0) next_track();
    else if (strcmp(method, "Previous") == 0) prev_track();
    else if (strcmp(method, "Pause") == 0) { if (cur >= 0 && !paused) toggle_pause(); }
    else if (strcmp(method, "Play") == 0) { if (cur < 0) next_track(); else if (paused) toggle_pause(); }
    else if (strcmp(method, "PlayPause") == 0) { if (cur < 0) next_track(); else toggle_pause(); }
    else if (strcmp(method, "Stop") == 0) { stop_child(); cur = q_last = -1; }
    else {
        media_bus.method_error(invocation, "org.freedesktop.DBus.Error.UnknownMethod", "Unknown method");
        return;
    }
    media_bus.method_return(invocation, NULL);
}

static GVariant *media_property(GDBusConnection *connection, const char *sender, const char *path,
                                const char *interface, const char *property, GError **error, void *data) {
    (void)connection; (void)sender; (void)path; (void)interface; (void)error; (void)data;
    if (strcmp(property, "PlaybackStatus") == 0)
        return media_bus.variant_string(cur < 0 ? "Stopped" : paused ? "Paused" : "Playing");
    if (strcmp(property, "Identity") == 0) return media_bus.variant_string("aqua");
    if (strcmp(property, "LoopStatus") == 0) return media_bus.variant_string(repeat == REP_ONE ? "Track" : repeat == REP_ALL ? "Playlist" : "None");
    if (strcmp(property, "Shuffle") == 0) return media_bus.variant_boolean(shuffle);
    if (strcmp(property, "Rate") == 0 || strcmp(property, "MinimumRate") == 0 || strcmp(property, "MaximumRate") == 0)
        return media_bus.variant_double(1.0);
    if (strcmp(property, "Volume") == 0) return media_bus.variant_double(volume / 100.0);
    if (strcmp(property, "Position") == 0) return media_bus.variant_int64(cur < 0 ? 0 : (long long)(elapsed() * 1000000));
    if (strcmp(property, "SupportedUriSchemes") == 0 || strcmp(property, "SupportedMimeTypes") == 0)
        return media_bus.variant_strv(NULL, 0);
    if (strcmp(property, "Metadata") == 0) {
        GVariant *entries[3];
        size_t count = 0;
        if (cur >= 0) {
            char track_id[80];
            snprintf(track_id, sizeof track_id, "/org/mpris/MediaPlayer2/Track/%d", cur);
            entries[count++] = media_bus.variant_entry(media_bus.variant_string("mpris:trackid"),
                media_bus.variant_wrap(media_bus.variant_object_path(track_id)));
            char name[1024];
            const char *title = disp_title(&tracks[cur], name, sizeof name);
            if (!media_bus.utf8_validate(title, -1, NULL)) title = "Unknown track";
            entries[count++] = media_bus.variant_entry(media_bus.variant_string("xesam:title"),
                media_bus.variant_wrap(media_bus.variant_string(title)));
            const char *artist = tracks[cur].artist;
            if (artist && *artist && media_bus.utf8_validate(artist, -1, NULL))
                entries[count++] = media_bus.variant_entry(media_bus.variant_string("xesam:artist"),
                    media_bus.variant_wrap(media_bus.variant_strv(&artist, 1)));
        }
        return media_bus.variant_array(media_bus.dict_type, entries, count);
    }
    return media_bus.variant_boolean(strcmp(property, "CanGoNext") == 0 || strcmp(property, "CanGoPrevious") == 0 ||
        strcmp(property, "CanPlay") == 0 || strcmp(property, "CanPause") == 0 || strcmp(property, "CanControl") == 0);
}

static MediaVTable media_vtable = { media_method, media_property, NULL, {NULL} };

static void media_keys_release(void) {
    if (media_bus.owner) media_bus.unown_name(media_bus.owner);
    if (media_bus.root) media_bus.unregister_object(media_bus.connection, media_bus.root);
    if (media_bus.player) media_bus.unregister_object(media_bus.connection, media_bus.player);
    if (media_bus.node) media_bus.node_unref(media_bus.node);
    if (media_bus.connection) media_bus.object_unref(media_bus.connection);
    if (media_bus.dict_type) media_bus.type_free(media_bus.dict_type);
}

static void media_keys_init(void) {
    media_bus.gio = dlopen("libgio-2.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    media_bus.glib = dlopen("libglib-2.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    media_bus.gobject = dlopen("libgobject-2.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!media_bus.gio || !media_bus.glib || !media_bus.gobject) return;
#define MEDIA_LOAD(handle, field, symbol) do { *(void **)(&media_bus.field) = dlsym(media_bus.handle, symbol); if (!media_bus.field) return; } while (0)
    MEDIA_LOAD(gio, bus_get, "g_bus_get_sync");
    MEDIA_LOAD(gio, node_new, "g_dbus_node_info_new_for_xml");
    MEDIA_LOAD(gio, node_interface, "g_dbus_node_info_lookup_interface");
    MEDIA_LOAD(gio, node_unref, "g_dbus_node_info_unref");
    MEDIA_LOAD(gio, register_object, "g_dbus_connection_register_object");
    MEDIA_LOAD(gio, unregister_object, "g_dbus_connection_unregister_object");
    MEDIA_LOAD(gio, own_name, "g_bus_own_name_on_connection");
    MEDIA_LOAD(gio, unown_name, "g_bus_unown_name");
    MEDIA_LOAD(gio, method_return, "g_dbus_method_invocation_return_value");
    MEDIA_LOAD(gio, method_error, "g_dbus_method_invocation_return_dbus_error");
    MEDIA_LOAD(gio, emit_signal, "g_dbus_connection_emit_signal");
    MEDIA_LOAD(gio, set_exit_on_close, "g_dbus_connection_set_exit_on_close");
    MEDIA_LOAD(gio, is_closed, "g_dbus_connection_is_closed");
    MEDIA_LOAD(glib, context_iteration, "g_main_context_iteration");
    MEDIA_LOAD(glib, variant_new, "g_variant_new");
    MEDIA_LOAD(glib, variant_string, "g_variant_new_string");
    MEDIA_LOAD(glib, variant_boolean, "g_variant_new_boolean");
    MEDIA_LOAD(glib, variant_double, "g_variant_new_double");
    MEDIA_LOAD(glib, variant_int64, "g_variant_new_int64");
    MEDIA_LOAD(glib, variant_object_path, "g_variant_new_object_path");
    MEDIA_LOAD(glib, variant_wrap, "g_variant_new_variant");
    MEDIA_LOAD(glib, variant_entry, "g_variant_new_dict_entry");
    MEDIA_LOAD(glib, variant_array, "g_variant_new_array");
    MEDIA_LOAD(glib, variant_strv, "g_variant_new_strv");
    MEDIA_LOAD(glib, utf8_validate, "g_utf8_validate");
    MEDIA_LOAD(glib, type_new, "g_variant_type_new");
    MEDIA_LOAD(glib, type_free, "g_variant_type_free");
    MEDIA_LOAD(gobject, object_unref, "g_object_unref");
#undef MEDIA_LOAD
    media_bus.connection = media_bus.bus_get(2, NULL, NULL);
    if (!media_bus.connection) return;
    media_bus.set_exit_on_close(media_bus.connection, 0);
    media_bus.node = media_bus.node_new(media_xml, NULL);
    media_bus.dict_type = media_bus.type_new("{sv}");
    if (!media_bus.node || !media_bus.dict_type) return;
    media_bus.root = media_bus.register_object(media_bus.connection, media_path,
        media_bus.node_interface(media_bus.node, "org.mpris.MediaPlayer2"), &media_vtable, NULL, NULL, NULL);
    media_bus.player = media_bus.register_object(media_bus.connection, media_path,
        media_bus.node_interface(media_bus.node, media_player), &media_vtable, NULL, NULL, NULL);
    if (media_bus.root && media_bus.player)
        media_bus.owner = media_bus.own_name(media_bus.connection, "org.mpris.MediaPlayer2.aqua", 0, NULL, NULL, NULL, NULL);
}

static void media_keys_poll(void) {
    static int last_cur = -2, last_paused = -1, last_repeat = -1, last_shuffle = -1;
    static int last_volume = -1, last_probed = -1;
    if (!media_bus.owner || media_bus.is_closed(media_bus.connection)) return;
    for (int count = 0; count < 16 && media_bus.context_iteration(NULL, 0); count++) { }
    int probed = cur >= 0 ? tracks[cur].probed : -1;
    if (cur != last_cur || paused != last_paused || repeat != last_repeat || shuffle != last_shuffle ||
        volume != last_volume || probed != last_probed) {
        const char *changed[] = {"PlaybackStatus", "Metadata", "LoopStatus", "Shuffle", "Volume"};
        GVariant *entries[5];
        for (size_t index = 0; index < 5; index++) {
            GVariant *value = media_property(NULL, NULL, NULL, media_player, changed[index], NULL, NULL);
            entries[index] = media_bus.variant_entry(media_bus.variant_string(changed[index]), media_bus.variant_wrap(value));
        }
        GVariant *values = media_bus.variant_array(media_bus.dict_type, entries, 5);
        GVariant *names = media_bus.variant_strv(NULL, 0);
        media_bus.emit_signal(media_bus.connection, NULL, media_path, "org.freedesktop.DBus.Properties", "PropertiesChanged",
            media_bus.variant_new("(s@a{sv}@as)", media_player, values, names), NULL);
        last_cur = cur; last_paused = paused; last_repeat = repeat; last_shuffle = shuffle;
        last_volume = volume; last_probed = probed;
    }
}
