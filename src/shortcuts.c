#include "../include/shortcuts.h"
#include "../include/recorder/recorder.h"
#include "../include/recorder/replay_save.h"
#include "../include/dbus.h"
#include "../include/utils.h"
#include "../include/log.h"

#include <dbus/dbus.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SHORTCUTS_ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))

/* Must match the basename of the installed desktop file. */
#define SHORTCUTS_APP_ID "com.dec05eba.gpu_screen_recorder"

/*
    Global shortcuts are registered through the xdg-desktop-portal
    org.freedesktop.portal.GlobalShortcuts portal. On KDE Plasma the portal
    backend stores them in KGlobalAccel, so they also show up in the KDE
    shortcut settings; on other desktops the portal backend provides the
    equivalent integration.
*/

#define SHORTCUTS_BUS_NAME "org.freedesktop.portal.Desktop"
#define SHORTCUTS_OBJECT_PATH "/org/freedesktop/portal/desktop"
#define SHORTCUTS_INTERFACE "org.freedesktop.portal.GlobalShortcuts"
#define SHORTCUTS_REQUEST_INTERFACE "org.freedesktop.portal.Request"
#define SHORTCUTS_SESSION_INTERFACE "org.freedesktop.portal.Session"
#define SHORTCUTS_REGISTRY_INTERFACE "org.freedesktop.host.portal.Registry"

/* The portal returns the request handle immediately, so this timeout is only for D-Bus itself, not for user interaction */
#define SHORTCUTS_DBUS_CALL_TIMEOUT_MS 10000
/* How often the portal thread wakes up when there are no events. Shortcut activation itself is wakeup driven */
#define SHORTCUTS_DBUS_READ_TIMEOUT_MS 200
#define SHORTCUTS_MAX_REQUEST_PATH 512
#define SHORTCUTS_MAX_SESSION_HANDLE 512
#define SHORTCUTS_MAX_TRIGGER_DESCRIPTION 256

/* Matches all signals used by the portal, the sender and session are verified before a signal is used */
static const char *shortcuts_match_rules[] = {
    "type='signal',interface='org.freedesktop.portal.Request',member='Response'",
    "type='signal',interface='org.freedesktop.portal.Session',member='Closed'",
    "type='signal',interface='org.freedesktop.portal.GlobalShortcuts'",
};

typedef enum {
    SHORTCUT_ACTION_SAVE_REPLAY,
    SHORTCUT_ACTION_TOGGLE_PAUSE,
    SHORTCUT_ACTION_TOGGLE_REPLAY_RECORDING,
    SHORTCUT_ACTION_START_REPLAY_RECORDING,
    SHORTCUT_ACTION_STOP_REPLAY_RECORDING,
    SHORTCUT_ACTION_STOP
} gsr_shortcut_action;

typedef struct {
    const char *id;
    const char *description;
    gsr_shortcut_action action;
    int save_replay_seconds;
} gsr_shortcut_definition;

typedef struct {
    const char *id;
    const char *description;
    gsr_shortcut_action action;
    int save_replay_seconds;
    const char *preferred_trigger;
    bool preferred_trigger_overridden;
    bool supported;
    bool bound;
} gsr_shortcut;

/* These IDs are persistent in the desktop portal configuration, so they must not be renamed without a good reason */
static const gsr_shortcut_definition shortcut_definitions[] = {
    { .id = "save-replay",                  .description = "Save the entire replay buffer",                 .action = SHORTCUT_ACTION_SAVE_REPLAY, .save_replay_seconds = GSR_SAVE_REPLAY_SECONDS_FULL },
    { .id = "save-replay-10-seconds",       .description = "Save the last 10 seconds of the replay buffer",  .action = SHORTCUT_ACTION_SAVE_REPLAY, .save_replay_seconds = 10 },
    { .id = "save-replay-30-seconds",       .description = "Save the last 30 seconds of the replay buffer",  .action = SHORTCUT_ACTION_SAVE_REPLAY, .save_replay_seconds = 30 },
    { .id = "save-replay-1-minute",         .description = "Save the last minute of the replay buffer",      .action = SHORTCUT_ACTION_SAVE_REPLAY, .save_replay_seconds = 60 },
    { .id = "save-replay-5-minutes",        .description = "Save the last 5 minutes of the replay buffer",   .action = SHORTCUT_ACTION_SAVE_REPLAY, .save_replay_seconds = 60 * 5 },
    { .id = "save-replay-10-minutes",       .description = "Save the last 10 minutes of the replay buffer",  .action = SHORTCUT_ACTION_SAVE_REPLAY, .save_replay_seconds = 60 * 10 },
    { .id = "save-replay-30-minutes",       .description = "Save the last 30 minutes of the replay buffer",  .action = SHORTCUT_ACTION_SAVE_REPLAY, .save_replay_seconds = 60 * 30 },
    { .id = "toggle-pause",                 .description = "Pause or resume recording",                      .action = SHORTCUT_ACTION_TOGGLE_PAUSE },
    { .id = "toggle-replay-recording",      .description = "Start or stop recording",                        .action = SHORTCUT_ACTION_TOGGLE_REPLAY_RECORDING },
    { .id = "start-replay-recording",       .description = "Start recording",                                .action = SHORTCUT_ACTION_START_REPLAY_RECORDING },
    { .id = "stop-replay-recording",        .description = "Stop recording",                                 .action = SHORTCUT_ACTION_STOP_REPLAY_RECORDING },
    { .id = "stop",                         .description = "Stop GPU Screen Recorder",                       .action = SHORTCUT_ACTION_STOP },
};

#define NUM_SHORTCUTS SHORTCUTS_ARRAY_SIZE(shortcut_definitions)

struct gsr_shortcuts {
    gsr_recorder *recorder;

    pthread_t thread;
    bool thread_created;
    atomic_bool stop_requested;

    DBusConnection *con;
    char *portal_sender;
    char *session_handle;
    bool session_closed;
    bool ready;
    unsigned int token_counter;
    char random_str[DBUS_RANDOM_STR_SIZE + 1];

    gsr_shortcut shortcuts[NUM_SHORTCUTS];
};

typedef bool (*shortcuts_response_handler)(gsr_shortcuts *self, uint32_t response_status, DBusMessageIter *results);

static int shortcuts_find_index_by_id(const char *id) {
    for(int i = 0; i < (int)NUM_SHORTCUTS; ++i) {
        if(strcmp(shortcut_definitions[i].id, id) == 0)
            return i;
    }
    return -1;
}

static int shortcuts_find_index_by_id_length(const char *id, size_t id_length) {
    for(int i = 0; i < (int)NUM_SHORTCUTS; ++i) {
        const char *definition_id = shortcut_definitions[i].id;
        if(strlen(definition_id) == id_length && memcmp(definition_id, id, id_length) == 0)
            return i;
    }
    return -1;
}

static bool shortcuts_action_is_supported(const gsr_recorder_settings *settings, gsr_shortcut_action action) {
    switch(action) {
        case SHORTCUT_ACTION_SAVE_REPLAY:
            return settings->is_replaying;
        case SHORTCUT_ACTION_TOGGLE_PAUSE:
            return !settings->is_replaying && !settings->is_livestream;
        case SHORTCUT_ACTION_TOGGLE_REPLAY_RECORDING:
        case SHORTCUT_ACTION_START_REPLAY_RECORDING:
        case SHORTCUT_ACTION_STOP_REPLAY_RECORDING:
            return settings->replay_recording_directory != NULL;
        case SHORTCUT_ACTION_STOP:
            return true;
    }
    return false;
}

/*
    Keep the same default hotkeys as GPU Screen Recorder uses elsewhere:
    ALT+1 starts/stops recording (or stops GPU Screen Recorder when there is no
    recording to start/stop), ALT+2 pauses/unpauses and ALT+3 saves a replay.
    These are only preferred triggers; the desktop portal lets the user change
    them, and -shortcuts-trigger overrides them.
*/
static void shortcuts_set_default_triggers(gsr_shortcuts *self) {
    const int toggle_index = shortcuts_find_index_by_id("toggle-replay-recording");
    const int pause_index = shortcuts_find_index_by_id("toggle-pause");
    const int save_replay_index = shortcuts_find_index_by_id("save-replay");
    const int stop_index = shortcuts_find_index_by_id("stop");

    if(toggle_index >= 0 && self->shortcuts[toggle_index].supported) {
        self->shortcuts[toggle_index].preferred_trigger = "ALT+1";
    } else if(stop_index >= 0 && self->shortcuts[stop_index].supported) {
        self->shortcuts[stop_index].preferred_trigger = "ALT+1";
    }

    if(pause_index >= 0 && self->shortcuts[pause_index].supported)
        self->shortcuts[pause_index].preferred_trigger = "ALT+2";

    if(save_replay_index >= 0 && self->shortcuts[save_replay_index].supported)
        self->shortcuts[save_replay_index].preferred_trigger = "ALT+3";
}

static void shortcuts_log_call_error(const char *operation, const DBusError *error) {
    const char *message = error && dbus_error_is_set(error) && error->message ? error->message : "unknown error";

    if(error && dbus_error_has_name(error, "org.freedesktop.portal.Error.NotAllowed")) {
        gsr_log(GSR_LOG_LEVEL_WARNING,
            "%s failed: %s. The GlobalShortcuts portal requires GPU Screen Recorder to have an application id; "
            "make sure the desktop file is installed or start it from a desktop entry/flatpak",
            operation, message);
    } else if(error && (dbus_error_has_name(error, DBUS_ERROR_SERVICE_UNKNOWN) ||
                        dbus_error_has_name(error, DBUS_ERROR_NAME_HAS_NO_OWNER) ||
                        dbus_error_has_name(error, DBUS_ERROR_UNKNOWN_METHOD) ||
                        dbus_error_has_name(error, DBUS_ERROR_UNKNOWN_INTERFACE) ||
                        dbus_error_has_name(error, DBUS_ERROR_NOT_SUPPORTED))) {
        gsr_log(GSR_LOG_LEVEL_WARNING, "%s failed because xdg-desktop-portal GlobalShortcuts is not available: %s", operation, message);
    } else {
        gsr_log(GSR_LOG_LEVEL_WARNING, "%s failed: %s", operation, message);
    }
}

static bool shortcuts_is_from_portal(const gsr_shortcuts *self, DBusMessage *message) {
    const char *sender = dbus_message_get_sender(message);
    return self->portal_sender && sender && strcmp(self->portal_sender, sender) == 0;
}

static bool shortcuts_append_string_variant(DBusMessageIter *dict, const char *key, const char *value) {
    DBusMessageIter entry;
    if(!dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry))
        return false;

    if(!dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key)) {
        dbus_message_iter_abandon_container(dict, &entry);
        return false;
    }

    DBusMessageIter variant;
    if(!dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, DBUS_TYPE_STRING_AS_STRING, &variant)) {
        dbus_message_iter_abandon_container(dict, &entry);
        return false;
    }

    if(!dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &value)) {
        dbus_message_iter_abandon_container(&entry, &variant);
        dbus_message_iter_abandon_container(dict, &entry);
        return false;
    }

    if(!dbus_message_iter_close_container(&entry, &variant)) {
        dbus_message_iter_abandon_container_if_open(&entry, &variant);
        dbus_message_iter_abandon_container(dict, &entry);
        return false;
    }

    return dbus_message_iter_close_container(dict, &entry);
}

static bool shortcuts_append_shortcut(DBusMessageIter *shortcuts_array, const gsr_shortcut *shortcut) {
    DBusMessageIter shortcut_struct;
    if(!dbus_message_iter_open_container(shortcuts_array, DBUS_TYPE_STRUCT, NULL, &shortcut_struct))
        return false;

    const char *id = shortcut->id;
    if(!dbus_message_iter_append_basic(&shortcut_struct, DBUS_TYPE_STRING, &id)) {
        dbus_message_iter_abandon_container(shortcuts_array, &shortcut_struct);
        return false;
    }

    DBusMessageIter properties;
    if(!dbus_message_iter_open_container(&shortcut_struct, DBUS_TYPE_ARRAY, "{sv}", &properties)) {
        dbus_message_iter_abandon_container(shortcuts_array, &shortcut_struct);
        return false;
    }

    if(!shortcuts_append_string_variant(&properties, "description", shortcut->description) ||
       (shortcut->preferred_trigger && shortcut->preferred_trigger[0] &&
        !shortcuts_append_string_variant(&properties, "preferred_trigger", shortcut->preferred_trigger))) {
        dbus_message_iter_abandon_container(&shortcut_struct, &properties);
        dbus_message_iter_abandon_container(shortcuts_array, &shortcut_struct);
        return false;
    }

    if(!dbus_message_iter_close_container(&shortcut_struct, &properties)) {
        dbus_message_iter_abandon_container_if_open(&shortcut_struct, &properties);
        dbus_message_iter_abandon_container(shortcuts_array, &shortcut_struct);
        return false;
    }

    return dbus_message_iter_close_container(shortcuts_array, &shortcut_struct);
}

static bool shortcuts_dict_find_variant(DBusMessageIter *dict, const char *key, DBusMessageIter *out_variant) {
    if(dbus_message_iter_get_arg_type(dict) != DBUS_TYPE_ARRAY)
        return false;

    DBusMessageIter it;
    dbus_message_iter_recurse(dict, &it);

    while(dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter entry;
        dbus_message_iter_recurse(&it, &entry);

        if(dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING) {
            const char *entry_key = NULL;
            dbus_message_iter_get_basic(&entry, &entry_key);

            if(entry_key && strcmp(entry_key, key) == 0) {
                if(!dbus_message_iter_next(&entry) || dbus_message_iter_get_arg_type(&entry) != DBUS_TYPE_VARIANT)
                    return false;

                *out_variant = entry;
                return true;
            }
        }

        dbus_message_iter_next(&it);
    }

    return false;
}

static bool shortcuts_dict_get_string(DBusMessageIter *dict, const char *key, char *buffer, size_t buffer_size) {
    DBusMessageIter variant;
    if(!shortcuts_dict_find_variant(dict, key, &variant))
        return false;

    DBusMessageIter value;
    dbus_message_iter_recurse(&variant, &value);
    if(dbus_message_iter_get_arg_type(&value) != DBUS_TYPE_STRING)
        return false;

    const char *string_value = NULL;
    dbus_message_iter_get_basic(&value, &string_value);
    if(!string_value || strlen(string_value) >= buffer_size)
        return false;

    snprintf(buffer, buffer_size, "%s", string_value);
    return true;
}

static int shortcuts_parse_bound_shortcuts(gsr_shortcuts *self, DBusMessageIter *shortcuts_array, bool bound[NUM_SHORTCUTS]) {
    if(dbus_message_iter_get_arg_type(shortcuts_array) != DBUS_TYPE_ARRAY)
        return 0;

    int count = 0;
    DBusMessageIter it;
    dbus_message_iter_recurse(shortcuts_array, &it);

    while(dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRUCT) {
        DBusMessageIter shortcut_struct;
        dbus_message_iter_recurse(&it, &shortcut_struct);

        const char *id = NULL;
        if(dbus_message_iter_get_arg_type(&shortcut_struct) == DBUS_TYPE_STRING)
            dbus_message_iter_get_basic(&shortcut_struct, &id);

        if(id) {
            const int index = shortcuts_find_index_by_id(id);
            if(index >= 0 && self->shortcuts[index].supported) {
                bool already_bound = bound[index];
                bound[index] = true;
                if(!already_bound)
                    ++count;

                char trigger_description[SHORTCUTS_MAX_TRIGGER_DESCRIPTION] = "";
                if(dbus_message_iter_next(&shortcut_struct) &&
                   shortcuts_dict_get_string(&shortcut_struct, "trigger_description", trigger_description, sizeof(trigger_description)) &&
                   trigger_description[0]) {
                    gsr_log(GSR_LOG_LEVEL_DEBUG, "bound global shortcut %s (%s)", id, trigger_description);
                } else {
                    gsr_log(GSR_LOG_LEVEL_DEBUG, "bound global shortcut %s", id);
                }
            }
        }

        dbus_message_iter_next(&it);
    }

    return count;
}

static void shortcuts_execute(gsr_shortcuts *self, const gsr_shortcut *shortcut) {
    if(!self->recorder)
        return;

    switch(shortcut->action) {
        case SHORTCUT_ACTION_SAVE_REPLAY:
            gsr_recorder_save_replay(self->recorder, shortcut->save_replay_seconds, GSR_RESTART_REPLAY_USE_OPTION);
            break;
        case SHORTCUT_ACTION_TOGGLE_PAUSE:
            gsr_recorder_toggle_pause(self->recorder);
            break;
        case SHORTCUT_ACTION_TOGGLE_REPLAY_RECORDING:
            gsr_recorder_toggle_replay_recording(self->recorder);
            break;
        case SHORTCUT_ACTION_START_REPLAY_RECORDING:
            gsr_recorder_start_replay_recording(self->recorder);
            break;
        case SHORTCUT_ACTION_STOP_REPLAY_RECORDING:
            gsr_recorder_stop_replay_recording(self->recorder);
            break;
        case SHORTCUT_ACTION_STOP:
            gsr_recorder_stop(self->recorder);
            break;
    }
}

static void shortcuts_handle_activated(gsr_shortcuts *self, DBusMessage *message) {
    if(!self->ready || self->session_closed || !self->session_handle)
        return;

    DBusMessageIter it;
    if(!dbus_message_iter_init(message, &it) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_OBJECT_PATH)
        return;

    const char *session_handle = NULL;
    dbus_message_iter_get_basic(&it, &session_handle);
    if(!session_handle || strcmp(session_handle, self->session_handle) != 0)
        return;

    if(!dbus_message_iter_next(&it) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING)
        return;

    const char *shortcut_id = NULL;
    dbus_message_iter_get_basic(&it, &shortcut_id);
    if(!shortcut_id)
        return;

    const int index = shortcuts_find_index_by_id(shortcut_id);
    if(index < 0 || !self->shortcuts[index].supported || !self->shortcuts[index].bound)
        return;

    gsr_log(GSR_LOG_LEVEL_INFO, "global shortcut activated: %s", shortcut_id);
    shortcuts_execute(self, &self->shortcuts[index]);
}

static void shortcuts_handle_shortcuts_changed(gsr_shortcuts *self, DBusMessage *message) {
    if(!self->session_handle)
        return;

    DBusMessageIter it;
    if(!dbus_message_iter_init(message, &it) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_OBJECT_PATH)
        return;

    const char *session_handle = NULL;
    dbus_message_iter_get_basic(&it, &session_handle);
    if(!session_handle || strcmp(session_handle, self->session_handle) != 0)
        return;

    if(!dbus_message_iter_next(&it) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY)
        return;

    bool bound[NUM_SHORTCUTS] = { false };
    const int count = shortcuts_parse_bound_shortcuts(self, &it, bound);

    for(int i = 0; i < (int)NUM_SHORTCUTS; ++i)
        self->shortcuts[i].bound = bound[i];

    gsr_log(GSR_LOG_LEVEL_INFO, "xdg-desktop-portal global shortcuts changed, %d shortcut%s bound", count, count == 1 ? "" : "s");
}

static void shortcuts_handle_session_closed(gsr_shortcuts *self, DBusMessage *message) {
    /* Session.Closed carries only an a{sv} details vardict; the session is identified by the signal path. */
    const char *session_path = dbus_message_get_path(message);
    if(!self->session_handle || !session_path || strcmp(session_path, self->session_handle) != 0)
        return;

    gsr_log(GSR_LOG_LEVEL_WARNING, "xdg-desktop-portal closed the global shortcuts session, global shortcuts are disabled");
    self->session_closed = true;
    self->ready = false;
}

static void shortcuts_handle_common_signal(gsr_shortcuts *self, DBusMessage *message) {
    if(!shortcuts_is_from_portal(self, message))
        return;

    if(dbus_message_is_signal(message, SHORTCUTS_INTERFACE, "Activated")) {
        shortcuts_handle_activated(self, message);
    } else if(dbus_message_is_signal(message, SHORTCUTS_INTERFACE, "ShortcutsChanged")) {
        shortcuts_handle_shortcuts_changed(self, message);
    } else if(dbus_message_is_signal(message, SHORTCUTS_SESSION_INTERFACE, "Closed")) {
        shortcuts_handle_session_closed(self, message);
    }
}

static bool shortcuts_handle_response(gsr_shortcuts *self, DBusMessage *message, shortcuts_response_handler handler) {
    DBusMessageIter it;
    if(!dbus_message_iter_init(message, &it) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_UINT32) {
        gsr_log(GSR_LOG_LEVEL_WARNING, "xdg-desktop-portal returned an invalid response");
        return false;
    }

    uint32_t response_status = 2;
    dbus_message_iter_get_basic(&it, &response_status);

    if(!dbus_message_iter_next(&it) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY) {
        gsr_log(GSR_LOG_LEVEL_WARNING, "xdg-desktop-portal returned an invalid response result");
        return false;
    }

    return handler(self, response_status, &it);
}

static bool shortcuts_wait_for_response(gsr_shortcuts *self, const char *request_path, shortcuts_response_handler handler) {
    while(!atomic_load(&self->stop_requested) && !self->session_closed) {
        if(!dbus_connection_read_write(self->con, SHORTCUTS_DBUS_READ_TIMEOUT_MS)) {
            gsr_log(GSR_LOG_LEVEL_WARNING, "lost connection to the D-Bus session bus, global shortcuts are disabled");
            return false;
        }

        DBusMessage *message = NULL;
        while((message = dbus_connection_pop_message(self->con))) {
            if(dbus_message_is_signal(message, SHORTCUTS_REQUEST_INTERFACE, "Response")) {
                const char *path = dbus_message_get_path(message);
                if(shortcuts_is_from_portal(self, message) && path && strcmp(path, request_path) == 0) {
                    const bool result = shortcuts_handle_response(self, message, handler);
                    dbus_message_unref(message);
                    return result;
                }
            } else {
                shortcuts_handle_common_signal(self, message);
            }

            dbus_message_unref(message);
        }
    }

    return false;
}

static bool shortcuts_call_request(gsr_shortcuts *self, DBusMessage *message, const char *operation, char *request_path, size_t request_path_size) {
    DBusError error;
    dbus_error_init(&error);

    DBusMessage *reply = dbus_connection_send_with_reply_and_block(self->con, message, SHORTCUTS_DBUS_CALL_TIMEOUT_MS, &error);
    if(!reply) {
        shortcuts_log_call_error(operation, &error);
        dbus_error_free(&error);
        return false;
    }
    dbus_error_free(&error);

    if(dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_ERROR) {
        DBusError reply_error;
        dbus_error_init(&reply_error);
        dbus_set_error_from_message(&reply_error, reply);
        shortcuts_log_call_error(operation, &reply_error);
        dbus_error_free(&reply_error);
        dbus_message_unref(reply);
        return false;
    }

    const char *sender = dbus_message_get_sender(reply);
    if(sender) {
        if(!self->portal_sender) {
            self->portal_sender = strdup(sender);
            if(!self->portal_sender) {
                gsr_log(GSR_LOG_LEVEL_ERROR, "failed to allocate portal sender name");
                dbus_message_unref(reply);
                return false;
            }
        } else if(strcmp(self->portal_sender, sender) != 0) {
            gsr_log(GSR_LOG_LEVEL_WARNING, "%s: xdg-desktop-portal sender changed, disabling global shortcuts", operation);
            dbus_message_unref(reply);
            return false;
        }
    }

    bool success = false;
    DBusMessageIter it;
    if(dbus_message_iter_init(reply, &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_OBJECT_PATH) {
        const char *path = NULL;
        dbus_message_iter_get_basic(&it, &path);
        if(path && strlen(path) < request_path_size) {
            snprintf(request_path, request_path_size, "%s", path);
            success = true;
        }
    }

    if(!success)
        gsr_log(GSR_LOG_LEVEL_WARNING, "%s: xdg-desktop-portal returned an invalid request handle", operation);

    dbus_message_unref(reply);
    return success;
}

static bool shortcuts_create_session_response(gsr_shortcuts *self, uint32_t response_status, DBusMessageIter *results) {
    if(response_status != 0) {
        gsr_log(GSR_LOG_LEVEL_WARNING, "xdg-desktop-portal refused to create a global shortcuts session (status %u)", response_status);
        return false;
    }

    char session_handle[SHORTCUTS_MAX_SESSION_HANDLE] = "";
    if(!shortcuts_dict_get_string(results, "session_handle", session_handle, sizeof(session_handle))) {
        gsr_log(GSR_LOG_LEVEL_WARNING, "xdg-desktop-portal did not return a global shortcuts session handle");
        return false;
    }

    if(!dbus_validate_path(session_handle, NULL)) {
        gsr_log(GSR_LOG_LEVEL_WARNING, "xdg-desktop-portal returned an invalid global shortcuts session handle");
        return false;
    }

    self->session_handle = strdup(session_handle);
    if(!self->session_handle) {
        gsr_log(GSR_LOG_LEVEL_ERROR, "failed to allocate global shortcuts session handle");
        return false;
    }

    return true;
}

static bool shortcuts_bind_response(gsr_shortcuts *self, uint32_t response_status, DBusMessageIter *results) {
    if(response_status == 1) {
        gsr_log(GSR_LOG_LEVEL_WARNING, "global shortcut registration was cancelled, global shortcuts are disabled");
        return false;
    } else if(response_status != 0) {
        gsr_log(GSR_LOG_LEVEL_WARNING, "xdg-desktop-portal failed to bind global shortcuts (status %u)", response_status);
        return false;
    }

    bool bound[NUM_SHORTCUTS] = { false };
    int count = 0;

    DBusMessageIter shortcuts_variant;
    if(shortcuts_dict_find_variant(results, "shortcuts", &shortcuts_variant)) {
        DBusMessageIter shortcuts_array;
        dbus_message_iter_recurse(&shortcuts_variant, &shortcuts_array);
        count = shortcuts_parse_bound_shortcuts(self, &shortcuts_array, bound);
    } else {
        /* Some backends don't return the bound shortcuts, assume the requested shortcuts were bound */
        for(int i = 0; i < (int)NUM_SHORTCUTS; ++i) {
            bound[i] = true;
            ++count;
        }
    }

    for(int i = 0; i < (int)NUM_SHORTCUTS; ++i)
        self->shortcuts[i].bound = bound[i];

    self->ready = true;

    if(count == 0)
        gsr_log(GSR_LOG_LEVEL_WARNING, "no global shortcuts were bound");
    else
        gsr_log(GSR_LOG_LEVEL_INFO, "registered %d global shortcut%s through xdg-desktop-portal", count, count == 1 ? "" : "s");

    return true;
}

static bool shortcuts_create_session(gsr_shortcuts *self) {
    char handle_token[64];
    char session_handle_token[64];
    snprintf(handle_token, sizeof(handle_token), "gsr_handle_%s_%u", self->random_str, self->token_counter++);
    snprintf(session_handle_token, sizeof(session_handle_token), "gsr_session_%s_%u", self->random_str, self->token_counter++);

    DBusMessage *message = dbus_message_new_method_call(SHORTCUTS_BUS_NAME, SHORTCUTS_OBJECT_PATH, SHORTCUTS_INTERFACE, "CreateSession");
    if(!message) {
        gsr_log(GSR_LOG_LEVEL_ERROR, "failed to allocate CreateSession message");
        return false;
    }

    bool success = false;
    DBusMessageIter it;
    dbus_message_iter_init_append(message, &it);

    DBusMessageIter options;
    if(dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &options)) {
        if(shortcuts_append_string_variant(&options, "handle_token", handle_token) &&
           shortcuts_append_string_variant(&options, "session_handle_token", session_handle_token) &&
           dbus_message_iter_close_container(&it, &options)) {
            success = true;
        } else {
            dbus_message_iter_abandon_container_if_open(&it, &options);
        }
    }

    char request_path[SHORTCUTS_MAX_REQUEST_PATH] = "";
    if(success)
        success = shortcuts_call_request(self, message, "CreateSession", request_path, sizeof(request_path));

    dbus_message_unref(message);
    if(!success)
        return false;

    return shortcuts_wait_for_response(self, request_path, shortcuts_create_session_response);
}

static bool shortcuts_bind_shortcuts(gsr_shortcuts *self) {
    char handle_token[64];
    snprintf(handle_token, sizeof(handle_token), "gsr_handle_%s_%u", self->random_str, self->token_counter++);

    DBusMessage *message = dbus_message_new_method_call(SHORTCUTS_BUS_NAME, SHORTCUTS_OBJECT_PATH, SHORTCUTS_INTERFACE, "BindShortcuts");
    if(!message) {
        gsr_log(GSR_LOG_LEVEL_ERROR, "failed to allocate BindShortcuts message");
        return false;
    }

    DBusMessageIter it;
    dbus_message_iter_init_append(message, &it);

    const char *session_handle = self->session_handle;
    bool success = dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &session_handle);

    DBusMessageIter shortcuts_array;
    if(success) {
        if(dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "(sa{sv})", &shortcuts_array)) {
            for(int i = 0; i < (int)NUM_SHORTCUTS; ++i) {
                if(!shortcuts_append_shortcut(&shortcuts_array, &self->shortcuts[i])) {
                    success = false;
                    break;
                }
            }

            if(success) {
                if(!dbus_message_iter_close_container(&it, &shortcuts_array)) {
                    dbus_message_iter_abandon_container_if_open(&it, &shortcuts_array);
                    success = false;
                }
            } else {
                dbus_message_iter_abandon_container_if_open(&it, &shortcuts_array);
            }
        } else {
            success = false;
        }
    }

    const char *parent_window = "";
    if(success && !dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &parent_window))
        success = false;

    DBusMessageIter options;
    if(success) {
        if(dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &options)) {
            if(!shortcuts_append_string_variant(&options, "handle_token", handle_token) ||
               !dbus_message_iter_close_container(&it, &options)) {
                dbus_message_iter_abandon_container_if_open(&it, &options);
                success = false;
            }
        } else {
            success = false;
        }
    }

    char request_path[SHORTCUTS_MAX_REQUEST_PATH] = "";
    if(success)
        success = shortcuts_call_request(self, message, "BindShortcuts", request_path, sizeof(request_path));

    dbus_message_unref(message);
    if(!success)
        return false;

    return shortcuts_wait_for_response(self, request_path, shortcuts_bind_response);
}

static bool shortcuts_setup(gsr_shortcuts *self) {
    if(!shortcuts_create_session(self))
        return false;

    if(self->session_closed || atomic_load(&self->stop_requested))
        return false;

    /*
        Always bind the complete, stable set of shortcut IDs. The portal stores
        user configuration per application, and backends may remove actions
        that are missing from a later BindShortcuts request. Binding only the
        current mode's subset would delete the bindings of the other modes.
        Unsupported actions are ignored when the portal activates them.
    */
    if(!shortcuts_bind_shortcuts(self))
        return false;

    return self->ready;
}

/*
    Host installs do not get an app id from the launcher reliably. Registering
    the desktop id on this private connection gives the portal the same stable
    app id that the Flatpak build gets from its sandbox. Older portals and
    Flatpak reject this call; CreateSession may still work with the implicit
    app id in those cases.
*/
static void shortcuts_register_app_id(gsr_shortcuts *self) {
    DBusMessage *message = dbus_message_new_method_call(SHORTCUTS_BUS_NAME, SHORTCUTS_OBJECT_PATH, SHORTCUTS_REGISTRY_INTERFACE, "Register");
    if(!message)
        return;

    DBusMessageIter it;
    dbus_message_iter_init_append(message, &it);

    const char *app_id = SHORTCUTS_APP_ID;
    bool success = dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &app_id);

    DBusMessageIter options;
    if(success) {
        if(dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &options)) {
            if(!dbus_message_iter_close_container(&it, &options))
                success = false;
        } else {
            success = false;
        }
    }

    if(success) {
        DBusError error;
        dbus_error_init(&error);
        DBusMessage *reply = dbus_connection_send_with_reply_and_block(self->con, message, SHORTCUTS_DBUS_CALL_TIMEOUT_MS, &error);
        if(!reply) {
            gsr_log(GSR_LOG_LEVEL_DEBUG, "failed to register global shortcuts app id '%s': %s", app_id, error.message ? error.message : "unknown error");
        } else {
            dbus_message_unref(reply);
        }
        dbus_error_free(&error);
    }

    dbus_message_unref(message);
}

static bool shortcuts_add_match_rules(gsr_shortcuts *self) {
    DBusError error;
    dbus_error_init(&error);

    for(size_t i = 0; i < SHORTCUTS_ARRAY_SIZE(shortcuts_match_rules); ++i) {
        dbus_bus_add_match(self->con, shortcuts_match_rules[i], &error);
        if(dbus_error_is_set(&error)) {
            gsr_log(GSR_LOG_LEVEL_WARNING, "failed to add D-Bus match rule for global shortcuts: %s", error.message ? error.message : "unknown error");
            dbus_error_free(&error);
            return false;
        }
    }

    dbus_connection_flush(self->con);
    return true;
}

static void shortcuts_remove_match_rules(gsr_shortcuts *self) {
    if(!self->con)
        return;

    DBusError error;
    dbus_error_init(&error);

    for(size_t i = 0; i < SHORTCUTS_ARRAY_SIZE(shortcuts_match_rules); ++i) {
        dbus_bus_remove_match(self->con, shortcuts_match_rules[i], &error);
        if(dbus_error_is_set(&error))
            dbus_error_free(&error);
    }

    dbus_connection_flush(self->con);
}

static void shortcuts_close_session(gsr_shortcuts *self) {
    if(!self->con || !self->session_handle)
        return;

    DBusMessage *message = dbus_message_new_method_call(SHORTCUTS_BUS_NAME, self->session_handle, SHORTCUTS_SESSION_INTERFACE, "Close");
    if(!message)
        return;

    dbus_connection_send(self->con, message, NULL);
    dbus_message_unref(message);
    dbus_connection_flush(self->con);
}

static void shortcuts_event_loop(gsr_shortcuts *self) {
    while(!atomic_load(&self->stop_requested) && !self->session_closed) {
        if(!dbus_connection_read_write(self->con, SHORTCUTS_DBUS_READ_TIMEOUT_MS)) {
            gsr_log(GSR_LOG_LEVEL_WARNING, "lost connection to the D-Bus session bus, global shortcuts are disabled");
            return;
        }

        DBusMessage *message = NULL;
        while((message = dbus_connection_pop_message(self->con))) {
            if(!dbus_message_is_signal(message, SHORTCUTS_REQUEST_INTERFACE, "Response"))
                shortcuts_handle_common_signal(self, message);
            dbus_message_unref(message);
        }
    }
}

static void* shortcuts_thread(void *userdata) {
    gsr_shortcuts *self = userdata;

    DBusError error;
    dbus_error_init(&error);

    self->con = dbus_bus_get_private(DBUS_BUS_SESSION, &error);
    if(!self->con) {
        gsr_log(GSR_LOG_LEVEL_WARNING, "failed to connect to the D-Bus session bus for global shortcuts: %s", error.message ? error.message : "unknown error");
        dbus_error_free(&error);
        return NULL;
    }
    dbus_error_free(&error);

    dbus_connection_set_exit_on_disconnect(self->con, FALSE);

    shortcuts_register_app_id(self);

    if(shortcuts_add_match_rules(self) && shortcuts_setup(self))
        shortcuts_event_loop(self);

    shortcuts_close_session(self);
    shortcuts_remove_match_rules(self);
    dbus_connection_close(self->con);
    dbus_connection_unref(self->con);
    self->con = NULL;
    return NULL;
}

static void shortcuts_free(gsr_shortcuts *self) {
    free(self->portal_sender);
    free(self->session_handle);
    free(self);
}

gsr_shortcuts* gsr_shortcuts_create(const gsr_recorder_settings *settings, gsr_recorder *recorder) {
    if(!settings || !recorder) {
        gsr_log(GSR_LOG_LEVEL_ERROR, "failed to create global shortcuts: missing settings or recorder");
        return NULL;
    }

    gsr_shortcuts *self = calloc(1, sizeof(gsr_shortcuts));
    if(!self) {
        gsr_log(GSR_LOG_LEVEL_ERROR, "failed to allocate global shortcuts");
        return NULL;
    }

    self->recorder = recorder;
    atomic_init(&self->stop_requested, false);

    self->random_str[DBUS_RANDOM_STR_SIZE] = '\0';
    if(!generate_random_characters_standard_alphabet(self->random_str, DBUS_RANDOM_STR_SIZE)) {
        gsr_log(GSR_LOG_LEVEL_ERROR, "failed to generate global shortcuts random token");
        shortcuts_free(self);
        return NULL;
    }

    for(int i = 0; i < (int)NUM_SHORTCUTS; ++i) {
        self->shortcuts[i].id = shortcut_definitions[i].id;
        self->shortcuts[i].description = shortcut_definitions[i].description;
        self->shortcuts[i].action = shortcut_definitions[i].action;
        self->shortcuts[i].save_replay_seconds = shortcut_definitions[i].save_replay_seconds;
        self->shortcuts[i].supported = shortcuts_action_is_supported(settings, shortcut_definitions[i].action);
    }

    shortcuts_set_default_triggers(self);

    for(int i = 0; i < settings->num_shortcut_triggers; ++i) {
        const char *trigger_spec = settings->shortcut_triggers ? settings->shortcut_triggers[i] : NULL;
        if(!trigger_spec)
            continue;

        const char *separator = strchr(trigger_spec, '=');
        if(!separator || separator == trigger_spec || separator[1] == '\0') {
            gsr_log(GSR_LOG_LEVEL_ERROR, "invalid -shortcuts-trigger value '%s', expected action=trigger", trigger_spec);
            shortcuts_free(self);
            return NULL;
        }

        const int index = shortcuts_find_index_by_id_length(trigger_spec, (size_t)(separator - trigger_spec));
        if(index < 0) {
            gsr_log(GSR_LOG_LEVEL_ERROR, "unknown shortcut action '%.*s' in -shortcuts-trigger", (int)(separator - trigger_spec), trigger_spec);
            shortcuts_free(self);
            return NULL;
        }

        if(self->shortcuts[index].preferred_trigger_overridden) {
            gsr_log(GSR_LOG_LEVEL_ERROR, "shortcut action '%s' is specified more than once in -shortcuts-trigger", self->shortcuts[index].id);
            shortcuts_free(self);
            return NULL;
        }

        if(!self->shortcuts[index].supported) {
            gsr_log(GSR_LOG_LEVEL_WARNING, "shortcut action '%s' is not available in the current recording mode, ignoring its trigger", self->shortcuts[index].id);
            continue;
        }

        if(separator[1] == '\0' || strlen(separator + 1) > 256 || strchr(separator + 1, '\n') || strchr(separator + 1, '\r')) {
            gsr_log(GSR_LOG_LEVEL_ERROR, "invalid trigger for shortcut action '%s'", self->shortcuts[index].id);
            shortcuts_free(self);
            return NULL;
        }

        self->shortcuts[index].preferred_trigger = separator + 1;
        self->shortcuts[index].preferred_trigger_overridden = true;
    }

    return self;
}

bool gsr_shortcuts_start(gsr_shortcuts *self) {
    if(!self)
        return false;

    if(self->thread_created)
        return true;

    atomic_store(&self->stop_requested, false);
    if(pthread_create(&self->thread, NULL, shortcuts_thread, self) != 0) {
        gsr_log(GSR_LOG_LEVEL_ERROR, "failed to create global shortcuts thread");
        return false;
    }

    self->thread_created = true;
    return true;
}

void gsr_shortcuts_stop(gsr_shortcuts *self) {
    if(!self || !self->thread_created)
        return;

    atomic_store(&self->stop_requested, true);
    pthread_join(self->thread, NULL);
    self->thread_created = false;
}

void gsr_shortcuts_destroy(gsr_shortcuts *self) {
    if(!self)
        return;

    gsr_shortcuts_stop(self);
    shortcuts_free(self);
}
