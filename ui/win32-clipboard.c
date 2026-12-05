/*
 * Windows host clipboard <-> QEMU clipboard (text and images), for any display.
 *
 * QEMU's clipboard reaches the host only through its display front ends
 * (gtk, vnc, dbus).  With -display none, as reims-ctl runs QEMU, the guest's
 * clipboard (qemu-vdagent chardev talking to spice-vdagent in the guest)
 * reaches no host clipboard.  This object is a clipboard peer that bridges
 * it to the Windows clipboard directly:
 *
 *   -object win32-clipboard,id=wcb
 *   -device virtio-serial-pci
 *   -chardev qemu-vdagent,id=vdagent,clipboard=on,mouse=off
 *   -device virtserialport,chardev=vdagent,name=com.redhat.spice.0
 *
 * A message-only window on a thread of its own watches the Windows clipboard
 * (WM_CLIPBOARDUPDATE) and hands changes to the main loop through a bottom
 * half; everything that touches the QEMU clipboard runs in the main loop.
 * What the guest copies is fetched as soon as the guest grabs the clipboard
 * and written to the Windows clipboard; what Windows holds is read when the
 * guest asks for it.
 *
 * Text: CF_UNICODETEXT, CRLF on Windows, LF towards the guest.
 * Images: towards the guest PNG, from the Windows clipboard's "PNG" format
 * (browsers, the Snipping Tool) or else its CF_DIB, converted; from the guest
 * PNG or TIFF, written as both "PNG" (keeps transparency) and CF_DIB (for
 * programs that read only bitmaps, composited on white).  Images are
 * converted with the Windows Imaging Component.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define COBJMACROS
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/aio.h"
#include "qemu/thread.h"
#include "qom/object.h"
#include "qom/object_interfaces.h"
#include "ui/clipboard.h"

#include <objbase.h>
#include <wincodec.h>

#define TYPE_WIN32_CLIPBOARD "win32-clipboard"
OBJECT_DECLARE_SIMPLE_TYPE(Win32Clipboard, WIN32_CLIPBOARD)

/* Text or encoded images larger than this are not copied. */
#define WCB_MAX_DATA (48 * 1024 * 1024)
/* Nor images with more pixels than this (32 bits each once decoded). */
#define WCB_MAX_PIXELS (64 * 1024 * 1024)

struct Win32Clipboard {
    Object parent_obj;

    QemuClipboardPeer peer;
    QemuThread thread;
    QemuSemaphore started;
    HWND hwnd;
    DWORD create_error;
    bool running;
    UINT cf_png;
    /* The guest clipboard info last written to the Windows clipboard ... */
    QemuClipboardInfo *pushed;
    /* ... and which of its types are on it. */
    uint32_t pushed_types;
};

static bool wcb_open(HWND hwnd)
{
    int i;

    /* Another program may hold the clipboard open for a moment. */
    for (i = 0; i < 20; i++) {
        if (OpenClipboard(hwnd)) {
            return true;
        }
        Sleep(10);
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* text                                                               */

/* UTF-8 text with any line ends -> CRLF line ends. */
static char *wcb_to_crlf(const char *s)
{
    GString *out = g_string_sized_new(strlen(s) + 16);

    for (; *s; s++) {
        if (*s == '\n' && (out->len == 0 || out->str[out->len - 1] != '\r')) {
            g_string_append_c(out, '\r');
        }
        g_string_append_c(out, *s);
    }
    return g_string_free(out, false);
}

/* CRLF -> LF, in place. */
static void wcb_to_lf(char *s)
{
    char *d = s;

    for (; *s; s++) {
        if (s[0] == '\r' && s[1] == '\n') {
            continue;
        }
        *d++ = *s;
    }
    *d = '\0';
}

/* The open clipboard's text as UTF-8 with LF line ends, or NULL. */
static char *wcb_get_text(void)
{
    char *text = NULL;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    const gunichar2 *w;

    if (!h || !(w = GlobalLock(h))) {
        return NULL;
    }
    {
        size_t max = GlobalSize(h) / sizeof(gunichar2);
        size_t len = 0;

        while (len < max && w[len]) {
            len++;
        }
        text = g_utf16_to_utf8(w, len, NULL, NULL, NULL);
    }
    GlobalUnlock(h);
    if (text) {
        wcb_to_lf(text);
        if (strlen(text) > WCB_MAX_DATA) {
            g_clear_pointer(&text, g_free);
        }
    }
    return text;
}

static HGLOBAL wcb_global_from(const void *data, size_t size)
{
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, size);
    void *p;

    if (!h) {
        return NULL;
    }
    p = GlobalLock(h);
    memcpy(p, data, size);
    GlobalUnlock(h);
    return h;
}

/* Puts text on the open clipboard. */
static void wcb_put_text(const void *data, uint32_t size)
{
    g_autofree char *raw = g_strndup(data, size);
    g_autofree char *valid = g_utf8_make_valid(raw, -1);
    g_autofree char *crlf = wcb_to_crlf(valid);
    g_autofree gunichar2 *w = NULL;
    glong wlen = 0;
    HGLOBAL h;

    w = g_utf8_to_utf16(crlf, -1, NULL, &wlen, NULL);
    if (!w) {
        return;
    }
    h = wcb_global_from(w, (wlen + 1) * sizeof(gunichar2));
    if (h && !SetClipboardData(CF_UNICODETEXT, h)) {
        GlobalFree(h);
    }
}

/* ------------------------------------------------------------------ */
/* images (Windows Imaging Component)                                 */

static IWICImagingFactory *wcb_wic(void)
{
    static IWICImagingFactory *factory;
    static bool tried;
    HRESULT hr;

    if (!tried) {
        tried = true;
        /* S_FALSE or RPC_E_CHANGED_MODE: COM is already up on this thread. */
        CoInitializeEx(NULL, COINIT_MULTITHREADED);
        hr = CoCreateInstance(&CLSID_WICImagingFactory, NULL,
                              CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory,
                              (void **)&factory);
        if (FAILED(hr)) {
            warn_report("win32-clipboard: no Windows Imaging Component "
                        "(0x%lx): images are not copied", (unsigned long)hr);
            factory = NULL;
        }
    }
    return factory;
}

/* Any image WIC reads (PNG, TIFF, BMP, ...) -> 32-bit BGRA, top-down. */
static bool wcb_decode(const void *data, size_t size,
                       uint32_t *width, uint32_t *height, uint8_t **bgra)
{
    IWICImagingFactory *f = wcb_wic();
    IWICStream *stream = NULL;
    IWICBitmapDecoder *dec = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICFormatConverter *conv = NULL;
    UINT w = 0, h = 0;
    bool ok = false;

    if (!f || size > UINT32_MAX ||
        FAILED(IWICImagingFactory_CreateStream(f, &stream)) ||
        FAILED(IWICStream_InitializeFromMemory(stream, (BYTE *)data,
                                               (DWORD)size)) ||
        FAILED(IWICImagingFactory_CreateDecoderFromStream(
                   f, (IStream *)stream, NULL,
                   WICDecodeMetadataCacheOnDemand, &dec)) ||
        FAILED(IWICBitmapDecoder_GetFrame(dec, 0, &frame)) ||
        FAILED(IWICImagingFactory_CreateFormatConverter(f, &conv)) ||
        FAILED(IWICFormatConverter_Initialize(
                   conv, (IWICBitmapSource *)frame,
                   &GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                   NULL, 0.0, WICBitmapPaletteTypeCustom)) ||
        FAILED(IWICFormatConverter_GetSize(conv, &w, &h)) ||
        !w || !h || (uint64_t)w * h > WCB_MAX_PIXELS) {
        goto out;
    }
    *bgra = g_malloc((size_t)w * h * 4);
    if (FAILED(IWICFormatConverter_CopyPixels(conv, NULL, w * 4,
                                              w * h * 4, *bgra))) {
        g_clear_pointer(bgra, g_free);
        goto out;
    }
    *width = w;
    *height = h;
    ok = true;
out:
    if (conv) {
        IWICFormatConverter_Release(conv);
    }
    if (frame) {
        IWICBitmapFrameDecode_Release(frame);
    }
    if (dec) {
        IWICBitmapDecoder_Release(dec);
    }
    if (stream) {
        IWICStream_Release(stream);
    }
    return ok;
}

/* 32-bit BGRA, top-down -> PNG. */
static bool wcb_encode_png(const uint8_t *bgra, uint32_t w, uint32_t h,
                           void **png, size_t *png_size)
{
    IWICImagingFactory *f = wcb_wic();
    IStream *mem = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *frame = NULL;
    IPropertyBag2 *props = NULL;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    HGLOBAL hg = NULL;
    STATSTG st;
    void *p;
    bool ok = false;

    if (!f ||
        FAILED(CreateStreamOnHGlobal(NULL, TRUE, &mem)) ||
        FAILED(IWICImagingFactory_CreateEncoder(f, &GUID_ContainerFormatPng,
                                                NULL, &enc)) ||
        FAILED(IWICBitmapEncoder_Initialize(enc, mem,
                                            WICBitmapEncoderNoCache)) ||
        FAILED(IWICBitmapEncoder_CreateNewFrame(enc, &frame, &props)) ||
        FAILED(IWICBitmapFrameEncode_Initialize(frame, props)) ||
        FAILED(IWICBitmapFrameEncode_SetSize(frame, w, h)) ||
        FAILED(IWICBitmapFrameEncode_SetPixelFormat(frame, &fmt)) ||
        !IsEqualGUID(&fmt, &GUID_WICPixelFormat32bppBGRA) ||
        FAILED(IWICBitmapFrameEncode_WritePixels(frame, h, w * 4, w * h * 4,
                                                 (BYTE *)bgra)) ||
        FAILED(IWICBitmapFrameEncode_Commit(frame)) ||
        FAILED(IWICBitmapEncoder_Commit(enc)) ||
        FAILED(GetHGlobalFromStream(mem, &hg)) ||
        FAILED(IStream_Stat(mem, &st, STATFLAG_NONAME)) ||
        st.cbSize.QuadPart > WCB_MAX_DATA ||
        !(p = GlobalLock(hg))) {
        goto out;
    }
    *png_size = st.cbSize.QuadPart;
    *png = g_memdup2(p, *png_size);
    GlobalUnlock(hg);
    ok = true;
out:
    if (props) {
        IPropertyBag2_Release(props);
    }
    if (frame) {
        IWICBitmapFrameEncode_Release(frame);
    }
    if (enc) {
        IWICBitmapEncoder_Release(enc);
    }
    if (mem) {
        IStream_Release(mem);
    }
    return ok;
}

/* The open clipboard's CF_DIB -> PNG. */
static bool wcb_dib_to_png(void **png, size_t *png_size)
{
    HANDLE h = GetClipboardData(CF_DIB);
    const BITMAPINFOHEADER *bi;
    BITMAPFILEHEADER fh = { 0 };
    size_t dib_size, extra = 0;
    g_autofree uint8_t *bmp = NULL;
    g_autofree uint8_t *bgra = NULL;
    uint32_t w, hgt;
    bool ok;

    if (!h || !(bi = GlobalLock(h))) {
        return false;
    }
    dib_size = GlobalSize(h);
    if (dib_size < sizeof(*bi) || bi->biSize > dib_size ||
        dib_size > WCB_MAX_DATA * 4) {
        GlobalUnlock(h);
        return false;
    }
    /* Where the pixels start: after the header, masks and colour table. */
    if (bi->biSize == sizeof(BITMAPINFOHEADER) &&
        bi->biCompression == BI_BITFIELDS) {
        extra += 3 * sizeof(DWORD);
    }
    if (bi->biBitCount <= 8) {
        extra += (bi->biClrUsed ? bi->biClrUsed : 1u << bi->biBitCount) *
                 sizeof(RGBQUAD);
    } else {
        extra += bi->biClrUsed * sizeof(RGBQUAD);
    }
    /* A BMP file is the DIB behind a file header. */
    fh.bfType = 0x4d42;
    fh.bfSize = sizeof(fh) + dib_size;
    fh.bfOffBits = sizeof(fh) + bi->biSize + extra;
    bmp = g_malloc(sizeof(fh) + dib_size);
    memcpy(bmp, &fh, sizeof(fh));
    memcpy(bmp + sizeof(fh), bi, dib_size);
    GlobalUnlock(h);

    ok = wcb_decode(bmp, sizeof(fh) + dib_size, &w, &hgt, &bgra) &&
         wcb_encode_png(bgra, w, hgt, png, png_size);
    return ok;
}

/* The open clipboard's image as PNG, or false. */
static bool wcb_get_png(Win32Clipboard *wcb, void **png, size_t *png_size)
{
    HANDLE h;

    if (wcb->cf_png && IsClipboardFormatAvailable(wcb->cf_png) &&
        (h = GetClipboardData(wcb->cf_png))) {
        const void *p = GlobalLock(h);
        size_t size = GlobalSize(h);

        if (p && size && size <= WCB_MAX_DATA) {
            *png = g_memdup2(p, size);
            *png_size = size;
            GlobalUnlock(h);
            return true;
        }
        if (p) {
            GlobalUnlock(h);
        }
    }
    if (IsClipboardFormatAvailable(CF_DIB)) {
        return wcb_dib_to_png(png, png_size);
    }
    return false;
}

/* 32-bit BGRA, top-down -> CF_DIB (bottom-up, composited on white). */
static HGLOBAL wcb_make_dib(const uint8_t *bgra, uint32_t w, uint32_t h)
{
    size_t stride = (size_t)w * 4;
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) +
                             stride * h);
    BITMAPINFOHEADER *bi;
    uint8_t *px;
    uint32_t x, y;

    if (!hg) {
        return NULL;
    }
    bi = GlobalLock(hg);
    memset(bi, 0, sizeof(*bi));
    bi->biSize = sizeof(*bi);
    bi->biWidth = w;
    bi->biHeight = h;
    bi->biPlanes = 1;
    bi->biBitCount = 32;
    bi->biCompression = BI_RGB;
    bi->biSizeImage = stride * h;
    px = (uint8_t *)(bi + 1);
    for (y = 0; y < h; y++) {
        const uint8_t *s = bgra + (size_t)y * stride;
        uint8_t *d = px + (size_t)(h - 1 - y) * stride;

        for (x = 0; x < w; x++, s += 4, d += 4) {
            unsigned a = s[3];

            d[0] = (s[0] * a + 255 * (255 - a)) / 255;
            d[1] = (s[1] * a + 255 * (255 - a)) / 255;
            d[2] = (s[2] * a + 255 * (255 - a)) / 255;
            d[3] = 255;
        }
    }
    GlobalUnlock(hg);
    return hg;
}

/* Puts a PNG or TIFF image on the open clipboard, as "PNG" and CF_DIB. */
static void wcb_put_image(Win32Clipboard *wcb, QemuClipboardType type,
                          const void *data, uint32_t size)
{
    g_autofree uint8_t *bgra = NULL;
    g_autofree void *png = NULL;
    size_t png_size = 0;
    uint32_t w, h;
    HGLOBAL hg;

    if (!wcb_decode(data, size, &w, &h, &bgra)) {
        warn_report("win32-clipboard: cannot read the guest's image");
        return;
    }
    if (type == QEMU_CLIPBOARD_TYPE_PNG) {
        png = g_memdup2(data, size);
        png_size = size;
    } else if (!wcb_encode_png(bgra, w, h, &png, &png_size)) {
        png = NULL;
    }
    if (png && wcb->cf_png) {
        hg = wcb_global_from(png, png_size);
        if (hg && !SetClipboardData(wcb->cf_png, hg)) {
            GlobalFree(hg);
        }
    }
    hg = wcb_make_dib(bgra, w, h);
    if (hg && !SetClipboardData(CF_DIB, hg)) {
        GlobalFree(hg);
    }
}

/* ------------------------------------------------------------------ */
/* QEMU clipboard peer                                                */

static bool wcb_host_has_image(Win32Clipboard *wcb)
{
    return (wcb->cf_png && IsClipboardFormatAvailable(wcb->cf_png)) ||
           IsClipboardFormatAvailable(CF_DIB);
}

/* Main loop: the Windows clipboard changed (or the guest just connected). */
static void wcb_host_changed_bh(void *opaque)
{
    Win32Clipboard *wcb = opaque;
    bool text = IsClipboardFormatAvailable(CF_UNICODETEXT);
    bool image = wcb_host_has_image(wcb);
    QemuClipboardInfo *info;

    if (!wcb->running) {
        return;
    }
    if (!text && !image) {
        qemu_clipboard_peer_release(&wcb->peer,
                                    QEMU_CLIPBOARD_SELECTION_CLIPBOARD);
        return;
    }
    info = qemu_clipboard_info_new(&wcb->peer,
                                   QEMU_CLIPBOARD_SELECTION_CLIPBOARD);
    info->types[QEMU_CLIPBOARD_TYPE_TEXT].available = text;
    info->types[QEMU_CLIPBOARD_TYPE_PNG].available = image;
    qemu_clipboard_update(info);
    qemu_clipboard_info_unref(info);
}

static void wcb_schedule_host_changed(Win32Clipboard *wcb)
{
    aio_bh_schedule_oneshot(qemu_get_aio_context(), wcb_host_changed_bh, wcb);
}

/* Main loop: a peer (the guest's agent) asks for the Windows clipboard. */
static void wcb_request(QemuClipboardInfo *info, QemuClipboardType type)
{
    Win32Clipboard *wcb = container_of(info->owner, Win32Clipboard, peer);
    g_autofree char *text = NULL;
    g_autofree void *png = NULL;
    size_t png_size = 0;
    bool have_png = false;

    if (type != QEMU_CLIPBOARD_TYPE_TEXT && type != QEMU_CLIPBOARD_TYPE_PNG) {
        return;
    }
    if (wcb_open(wcb->hwnd)) {
        if (type == QEMU_CLIPBOARD_TYPE_TEXT) {
            text = wcb_get_text();
        } else {
            have_png = wcb_get_png(wcb, &png, &png_size);
        }
        CloseClipboard();
    }
    if (type == QEMU_CLIPBOARD_TYPE_TEXT) {
        if (!text) {
            text = g_strdup("");
        }
        /* Never zero bytes: a peer waits for data that is not NULL. */
        qemu_clipboard_set_data(&wcb->peer, info, type,
                                text[0] ? strlen(text) : 1, text, true);
    } else if (have_png) {
        qemu_clipboard_set_data(&wcb->peer, info, type, png_size, png, true);
    } else {
        warn_report("win32-clipboard: cannot read the Windows clipboard's "
                    "image");
    }
}

/* The types of @info this peer copies to Windows: text, and one image. */
static uint32_t wcb_wanted_types(QemuClipboardInfo *info)
{
    uint32_t want = 0;

    if (info->types[QEMU_CLIPBOARD_TYPE_TEXT].available) {
        want |= 1 << QEMU_CLIPBOARD_TYPE_TEXT;
    }
    if (info->types[QEMU_CLIPBOARD_TYPE_PNG].available) {
        want |= 1 << QEMU_CLIPBOARD_TYPE_PNG;
    } else if (info->types[QEMU_CLIPBOARD_TYPE_TIFF].available) {
        want |= 1 << QEMU_CLIPBOARD_TYPE_TIFF;
    }
    return want;
}

static void wcb_update_info(Win32Clipboard *wcb, QemuClipboardInfo *info)
{
    uint32_t want, type;
    bool fresh;

    if (info->selection != QEMU_CLIPBOARD_SELECTION_CLIPBOARD ||
        !info->owner || info->owner == &wcb->peer) {
        return;
    }
    want = wcb_wanted_types(info);
    fresh = wcb->pushed != info;
    for (type = 0; type < QEMU_CLIPBOARD_TYPE__COUNT; type++) {
        QemuClipboardContent *c = &info->types[type];

        if (!(want & (1 << type))) {
            continue;
        }
        if (!c->data) {
            /* The guest grabbed the clipboard: fetch what it holds now. */
            qemu_clipboard_request(info, type);
            continue;
        }
        if ((!fresh && (wcb->pushed_types & (1 << type))) ||
            c->size > WCB_MAX_DATA) {
            continue;
        }
        if (!wcb_open(wcb->hwnd)) {
            warn_report("win32-clipboard: cannot open the Windows clipboard");
            return;
        }
        if (fresh) {
            EmptyClipboard();
            qemu_clipboard_info_unref(wcb->pushed);
            wcb->pushed = qemu_clipboard_info_ref(info);
            wcb->pushed_types = 0;
            fresh = false;
        } else if (GetClipboardOwner() != wcb->hwnd) {
            /* Someone copied something else meanwhile: leave it. */
            CloseClipboard();
            return;
        }
        if (type == QEMU_CLIPBOARD_TYPE_TEXT) {
            wcb_put_text(c->data, c->size);
        } else {
            wcb_put_image(wcb, type, c->data, c->size);
        }
        wcb->pushed_types |= 1 << type;
        CloseClipboard();
    }
}

static void wcb_notify(Notifier *notifier, void *data)
{
    Win32Clipboard *wcb = container_of(notifier, Win32Clipboard,
                                       peer.notifier);
    QemuClipboardNotify *notify = data;

    switch (notify->type) {
    case QEMU_CLIPBOARD_UPDATE_INFO:
        wcb_update_info(wcb, notify->info);
        break;
    case QEMU_CLIPBOARD_PEER_UPDATE:
        /* The guest's agent connected: offer it what Windows holds. */
        if (notify->peer_update.registered && notify->peer_update.peer->guest) {
            wcb_schedule_host_changed(wcb);
        }
        break;
    case QEMU_CLIPBOARD_RESET_SERIAL:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* the watcher thread and the object                                  */

static LRESULT CALLBACK wcb_wndproc(HWND hwnd, UINT msg,
                                    WPARAM wparam, LPARAM lparam)
{
    Win32Clipboard *wcb = (Win32Clipboard *)GetWindowLongPtrW(hwnd,
                                                              GWLP_USERDATA);

    switch (msg) {
    case WM_CLIPBOARDUPDATE:
        /* Our own writes come back here too: skip them. */
        if (wcb && GetClipboardOwner() != hwnd) {
            wcb_schedule_host_changed(wcb);
        }
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

static void *wcb_thread(void *opaque)
{
    Win32Clipboard *wcb = opaque;
    HINSTANCE inst = GetModuleHandleW(NULL);
    WNDCLASSW wc = {
        .lpfnWndProc = wcb_wndproc,
        .hInstance = inst,
        .lpszClassName = L"QemuWin32Clipboard",
    };
    MSG msg;

    RegisterClassW(&wc);
    wcb->hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0,
                                HWND_MESSAGE, NULL, inst, NULL);
    if (wcb->hwnd) {
        SetWindowLongPtrW(wcb->hwnd, GWLP_USERDATA, (LONG_PTR)wcb);
        if (!AddClipboardFormatListener(wcb->hwnd)) {
            wcb->create_error = GetLastError();
            DestroyWindow(wcb->hwnd);
            wcb->hwnd = NULL;
        }
    } else {
        wcb->create_error = GetLastError();
    }
    qemu_sem_post(&wcb->started);
    if (!wcb->hwnd) {
        return NULL;
    }
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return NULL;
}

static void wcb_complete(UserCreatable *uc, Error **errp)
{
    Win32Clipboard *wcb = WIN32_CLIPBOARD(uc);

    wcb->cf_png = RegisterClipboardFormatW(L"PNG");
    qemu_sem_init(&wcb->started, 0);
    qemu_thread_create(&wcb->thread, "win32-clipboard", wcb_thread, wcb,
                       QEMU_THREAD_JOINABLE);
    qemu_sem_wait(&wcb->started);
    if (!wcb->hwnd) {
        qemu_thread_join(&wcb->thread);
        error_setg(errp, "win32-clipboard: cannot watch the Windows "
                   "clipboard (error %lu)", (unsigned long)wcb->create_error);
        return;
    }

    wcb->peer.name = "win32";
    wcb->peer.notifier.notify = wcb_notify;
    wcb->peer.request = wcb_request;
    wcb->running = true;
    qemu_clipboard_peer_register(&wcb->peer);
    wcb_schedule_host_changed(wcb);
}

static void wcb_finalize(Object *obj)
{
    Win32Clipboard *wcb = WIN32_CLIPBOARD(obj);

    if (wcb->running) {
        wcb->running = false;
        qemu_clipboard_peer_unregister(&wcb->peer);
        PostMessageW(wcb->hwnd, WM_CLOSE, 0, 0);
        qemu_thread_join(&wcb->thread);
    }
    qemu_clipboard_info_unref(wcb->pushed);
}

static void wcb_class_init(ObjectClass *oc, const void *data)
{
    UserCreatableClass *ucc = USER_CREATABLE_CLASS(oc);

    ucc->complete = wcb_complete;
}

static const TypeInfo wcb_info = {
    .name = TYPE_WIN32_CLIPBOARD,
    .parent = TYPE_OBJECT,
    .instance_size = sizeof(Win32Clipboard),
    .instance_finalize = wcb_finalize,
    .class_init = wcb_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_USER_CREATABLE },
        { }
    },
};

static void wcb_register_types(void)
{
    type_register_static(&wcb_info);
}

type_init(wcb_register_types);
