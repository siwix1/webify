// bridge.c - Thin C bridge between Go and libfreerdp
// Runs an RDP connection headlessly, captures framebuffer updates,
// and forwards keyboard/mouse input from Go callbacks.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include <freerdp/freerdp.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/gdi/gfx.h>
#include <freerdp/channels/channels.h>
#include <freerdp/input.h>
#include <freerdp/settings.h>

// Forward declarations for Go callbacks
extern void goOnBitmapUpdate(int sessionID, int x, int y, int w, int h,
                             void* data, int stride, int size);
extern void goOnReady(int sessionID, int width, int height);
extern void goOnDisconnect(int sessionID);

// Session instance tracking (up to 256 concurrent sessions)
#define MAX_SESSIONS 256
static freerdp* session_instances[MAX_SESSIONS];
static pthread_mutex_t session_lock = PTHREAD_MUTEX_INITIALIZER;

static void register_session(int id, freerdp* instance) {
    pthread_mutex_lock(&session_lock);
    if (id > 0 && id < MAX_SESSIONS)
        session_instances[id] = instance;
    pthread_mutex_unlock(&session_lock);
}

static void unregister_session(int id) {
    pthread_mutex_lock(&session_lock);
    if (id > 0 && id < MAX_SESSIONS)
        session_instances[id] = NULL;
    pthread_mutex_unlock(&session_lock);
}

static freerdp* get_session_instance(int id) {
    freerdp* inst = NULL;
    pthread_mutex_lock(&session_lock);
    if (id > 0 && id < MAX_SESSIONS)
        inst = session_instances[id];
    pthread_mutex_unlock(&session_lock);
    return inst;
}

// Custom context that holds our session ID
typedef struct {
    rdpClientContext common;
    int sessionID;
} webifyContext;

static BOOL wf_begin_paint(rdpContext* context) {
    return TRUE;
}

static BOOL wf_end_paint(rdpContext* context) {
    rdpGdi* gdi = context->gdi;
    webifyContext* wfc = (webifyContext*)context;

    if (gdi->primary->hdc->hwnd->invalid->null)
        return TRUE;

    int x = gdi->primary->hdc->hwnd->invalid->x;
    int y = gdi->primary->hdc->hwnd->invalid->y;
    int w = gdi->primary->hdc->hwnd->invalid->w;
    int h = gdi->primary->hdc->hwnd->invalid->h;

    int bpp = 4; // BGRA
    int stride = gdi->stride;
    int regionSize = w * h * bpp;

    unsigned char* regionBuf = (unsigned char*)malloc(regionSize);
    if (!regionBuf) return TRUE;

    for (int row = 0; row < h; row++) {
        int srcOffset = ((y + row) * stride) + (x * bpp);
        int dstOffset = row * w * bpp;
        memcpy(regionBuf + dstOffset, gdi->primary_buffer + srcOffset, w * bpp);
    }

    goOnBitmapUpdate(wfc->sessionID, x, y, w, h, regionBuf, w * bpp, regionSize);
    free(regionBuf);

    return TRUE;
}

static BOOL wf_pre_connect(freerdp* instance) {
    rdpSettings* settings = instance->context->settings;

    if (!freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth, 32))
        return FALSE;

    return TRUE;
}

static BOOL wf_post_connect(freerdp* instance) {
    rdpContext* context = instance->context;
    webifyContext* wfc = (webifyContext*)context;

    if (!gdi_init(instance, PIXEL_FORMAT_BGRA32))
        return FALSE;

    rdpGdi* gdi = context->gdi;

    context->update->BeginPaint = wf_begin_paint;
    context->update->EndPaint = wf_end_paint;

    goOnReady(wfc->sessionID, gdi->width, gdi->height);
    return TRUE;
}

static void wf_post_disconnect(freerdp* instance) {
    webifyContext* wfc = (webifyContext*)instance->context;
    unregister_session(wfc->sessionID);
    goOnDisconnect(wfc->sessionID);

    if (instance->context->gdi)
        gdi_free(instance);
}

static DWORD wf_verify_certificate_ex(freerdp* instance, const char* host, UINT16 port,
                                        const char* common_name, const char* subject,
                                        const char* issuer, const char* fingerprint,
                                        DWORD flags) {
    return 1; // Auto-accept
}

static DWORD wf_verify_changed_certificate_ex(freerdp* instance, const char* host, UINT16 port,
                                                const char* common_name, const char* subject,
                                                const char* issuer, const char* new_fingerprint,
                                                const char* old_subject, const char* old_issuer,
                                                const char* old_fingerprint, DWORD flags) {
    return 1;
}

static BOOL wf_authenticate(freerdp* instance, char** username, char** password, char** domain) {
    return TRUE; // Credentials already set in settings
}

// Start an RDP session - called from Go (blocks until disconnected)
// If program is non-NULL, launch in RemoteApp mode (only that app is visible)
int rdp_connect(int sessionID, const char* hostname, int port,
                const char* username, const char* password, int width, int height,
                const char* program) {
    freerdp* instance = freerdp_new();
    if (!instance)
        return -1;

    instance->ContextSize = sizeof(webifyContext);
    instance->PreConnect = wf_pre_connect;
    instance->PostConnect = wf_post_connect;
    instance->PostDisconnect = wf_post_disconnect;
    instance->VerifyCertificateEx = wf_verify_certificate_ex;
    instance->VerifyChangedCertificateEx = wf_verify_changed_certificate_ex;
    instance->Authenticate = wf_authenticate;

    if (!freerdp_context_new(instance)) {
        freerdp_free(instance);
        return -2;
    }

    webifyContext* wfc = (webifyContext*)instance->context;
    wfc->sessionID = sessionID;

    rdpSettings* settings = instance->context->settings;
    freerdp_settings_set_string(settings, FreeRDP_ServerHostname, hostname);
    freerdp_settings_set_uint32(settings, FreeRDP_ServerPort, (UINT32)port);
    freerdp_settings_set_string(settings, FreeRDP_Username, username);
    freerdp_settings_set_string(settings, FreeRDP_Password, password);
    freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, (UINT32)width);
    freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, (UINT32)height);

    // Performance settings
    freerdp_settings_set_bool(settings, FreeRDP_FastPathOutput, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_FastPathInput, TRUE);
    freerdp_settings_set_uint32(settings, FreeRDP_PerformanceFlags,
                                 PERF_DISABLE_WALLPAPER | PERF_DISABLE_FULLWINDOWDRAG |
                                 PERF_DISABLE_MENUANIMATIONS | PERF_DISABLE_THEMING);

    // Security - NLA required by server
    freerdp_settings_set_bool(settings, FreeRDP_NlaSecurity, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_TlsSecurity, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_RdpSecurity, TRUE);

    // Launch a specific application as the shell instead of explorer.exe
    if (program && strlen(program) > 0) {
        freerdp_settings_set_string(settings, FreeRDP_AlternateShell, program);
        freerdp_settings_set_string(settings, FreeRDP_ShellWorkingDirectory, "");
    }

    // Register before connecting so input can be sent once ready
    register_session(sessionID, instance);

    if (!freerdp_connect(instance)) {
        unregister_session(sessionID);
        freerdp_context_free(instance);
        freerdp_free(instance);
        return -3;
    }

    // Event loop
    while (!freerdp_shall_disconnect_context(instance->context)) {
        DWORD nCount = 0;
        HANDLE handles[64] = {0};

        nCount = freerdp_get_event_handles(instance->context, handles, 64);
        if (nCount == 0) break;

        DWORD status = WaitForMultipleObjects(nCount, handles, FALSE, 100);
        if (status == WAIT_FAILED) break;

        if (!freerdp_check_event_handles(instance->context)) {
            if (freerdp_get_last_error(instance->context) == FREERDP_ERROR_SUCCESS)
                continue;
            break;
        }
    }

    freerdp_disconnect(instance);
    unregister_session(sessionID);
    freerdp_context_free(instance);
    freerdp_free(instance);

    return 0;
}

// Send mouse event by session ID - called from Go
void rdp_send_mouse(int sessionID, int flags, int x, int y) {
    freerdp* inst = get_session_instance(sessionID);
    if (inst && inst->context && inst->context->input) {
        freerdp_input_send_mouse_event(inst->context->input,
                                        (UINT16)flags, (UINT16)x, (UINT16)y);
    }
}

// Send keyboard event by session ID - called from Go
// flags: from JS (0x0100 = extended, 0x8000 = release)
// code: scan code (lower 8 bits)
void rdp_send_key(int sessionID, int flags, int code) {
    freerdp* inst = get_session_instance(sessionID);
    if (inst && inst->context && inst->context->input) {
        BOOL down = !(flags & KBD_FLAGS_RELEASE);
        UINT32 rdp_scancode = (UINT32)code;
        if (flags & KBD_FLAGS_EXTENDED)
            rdp_scancode |= 0x100; // KBDEXT flag in rdp_scancode format
        freerdp_input_send_keyboard_event_ex(inst->context->input, down, FALSE, rdp_scancode);
    }
}

// Send unicode character by session ID - called from Go
// Used for clipboard paste: sends key-down then key-up for a UTF-16 code point
void rdp_send_unicode(int sessionID, int code) {
    freerdp* inst = get_session_instance(sessionID);
    if (inst && inst->context && inst->context->input) {
        freerdp_input_send_unicode_keyboard_event(inst->context->input, 0, (UINT16)code);
        freerdp_input_send_unicode_keyboard_event(inst->context->input, KBD_FLAGS_RELEASE, (UINT16)code);
    }
}

// Disconnect a session by ID - called from Go
void rdp_disconnect_session(int sessionID) {
    freerdp* inst = get_session_instance(sessionID);
    if (inst && inst->context) {
        freerdp_abort_connect_context(inst->context);
    }
}
