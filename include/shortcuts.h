#ifndef GSR_SHORTCUTS_H
#define GSR_SHORTCUTS_H

#include <stdbool.h>
#include "recorder/settings.h"

typedef struct gsr_recorder gsr_recorder;
typedef struct gsr_shortcuts gsr_shortcuts;

/*
    Registers global shortcuts for the running recorder through the
    org.freedesktop.portal.GlobalShortcuts desktop portal.

    The shortcuts are registered from a separate thread so that the portal
    dialog (shown by the desktop on the first registration) never blocks
    recording. The portal is only contacted by gsr_shortcuts_start, which
    means a missing or old portal only disables the shortcuts; it never makes
    GPU Screen Recorder fail to start.

    Returns NULL when the shortcut configuration is invalid or on allocation
    failure.
*/
gsr_shortcuts* gsr_shortcuts_create(const gsr_recorder_settings *settings, gsr_recorder *recorder);

/* Starts the portal thread. Returns false if the thread could not be created. */
bool gsr_shortcuts_start(gsr_shortcuts *self);

/* Stops the portal thread and waits for it to finish. Safe to call multiple times. */
void gsr_shortcuts_stop(gsr_shortcuts *self);

/* Calls gsr_shortcuts_stop, if needed, and frees |self|. |self| may be NULL. */
void gsr_shortcuts_destroy(gsr_shortcuts *self);

#endif /* GSR_SHORTCUTS_H */
