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
#include <freerdp/client/cmdline.h>
#include <freerdp/channels/channels.h>
#include <freerdp/input.h>
#include <freerdp/settings.h>

// Forward declarations for Go callbacks
extern void goOnBitmapUpdate(int sessionID, int x, int y, int w, int h,
                             void* data, int stride, int size);
extern void goOnReady(int sessionID, int width, int height);
extern void goOnDisconnect(int sessionID);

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

    // Calculate the region to send
    int bpp = 4; // BGRA
    int stride = gdi->stride;
    int regionSize = w * h * bpp;

    // Copy the dirty region from the primary buffer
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

    // Use standard RDP graphics pipeline
    if (!freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth, 32))
        return FALSE;

    PubSub_SubscribeChannelConnected(instance->context->pubSub,
                                      NULL); // Channels handled by gdi_init

    return TRUE;
}

static BOOL wf_post_connect(freerdp* instance) {
    rdpContext* context = instance->context;
    webifyContext* wfc = (webifyContext*)context;

    if (!gdi_init(instance, PIXEL_FORMAT_BGRA32))
        return FALSE;

    rdpGdi* gdi = context->gdi;

    // Set up paint callbacks
    context->update->BeginPaint = wf_begin_paint;
    context->update->EndPaint = wf_end_paint;

    goOnReady(wfc->sessionID, gdi->width, gdi->height);
    return TRUE;
}

static void wf_post_disconnect(freerdp* instance) {
    webifyContext* wfc = (webifyContext*)instance->context;
    goOnDisconnect(wfc->sessionID);

    if (instance->context->gdi)
        gdi_free(instance);
}

static DWORD wf_verify_certificate_ex(freerdp* instance, const char* host, UINT16 port,
                                        const char* common_name, const char* subject,
                                        const char* issuer, const char* fingerprint,
                                        DWORD flags) {
    // Auto-accept certificates (user trusts the target)
    return 1;
}

static DWORD wf_verify_changed_certificate_ex(freerdp* instance, const char* host, UINT16 port,
                                                const char* common_name, const char* subject,
                                                const char* issuer, const char* new_fingerprint,
                                                const char* old_subject, const char* old_issuer,
                                                const char* old_fingerprint, DWORD flags) {
    return 1;
}

static BOOL wf_authenticate(freerdp* instance, char** username, char** password, char** domain) {
    // Credentials are already set in settings
    return TRUE;
}

// Start an RDP session - called from Go
int rdp_connect(int sessionID, const char* hostname, int port,
                const char* username, const char* password, int width, int height) {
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

    // Security - try NLA first, fall back
    freerdp_settings_set_bool(settings, FreeRDP_NlaSecurity, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_TlsSecurity, TRUE);
    freerdp_settings_set_bool(settings, FreeRDP_RdpSecurity, TRUE);

    if (!freerdp_connect(instance)) {
        freerdp_context_free(instance);
        freerdp_free(instance);
        return -3;
    }

    // Run the event loop in this thread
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
    freerdp_context_free(instance);
    freerdp_free(instance);

    return 0;
}

// Send mouse event - called from Go
void rdp_send_mouse(freerdp* instance, int flags, int x, int y) {
    if (instance && instance->context && instance->context->input) {
        freerdp_input_send_mouse_event(instance->context->input,
                                        (UINT16)flags, (UINT16)x, (UINT16)y);
    }
}

// Send keyboard event - called from Go
void rdp_send_key(freerdp* instance, int flags, int code) {
    if (instance && instance->context && instance->context->input) {
        freerdp_input_send_keyboard_event(instance->context->input,
                                           (UINT16)flags, (UINT8)code);
    }
}
