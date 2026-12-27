/* IziTemp: CPU and GPU temperature on the ID-COOLING SPACE LCD (USB 1D6B:0121),
   replacing SPACE LCD Software. Runs in the tray; can upload your own picture or video
   to the cooler and draw the temperatures on top of it.

   CPU: Gigabyte firmware sensor through WMI (GSA1_ACPIMethod.ZFCGetCurrentTemp, sensor 2,
        read-only, no driver needed; needs administrator rights, asked by the manifest).
   GPU: NVIDIA NVML (nvml.dll, installed with the graphics driver).

   Build (w64devkit):
     windres izitemp.rc -O coff -o izitemp.res.o
     gcc -O2 -s -mwindows -o IziTemp.exe izitemp.c izitemp.res.o -lole32 -loleaut32 -lwbemuuid -lgdi32 -ladvapi32 -lshell32 -lcomdlg32 -lpdh -lcomctl32 -lmfplat -lmfreadwrite -lm

   Uploads are converted with Windows itself (WIC for pictures and GIFs, Media Foundation
   for videos and the H.264 encoder), so no ffmpeg is needed.
*/

#define COBJMACROS
#include <windows.h>
#include <wbemidl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <shellapi.h>
#include <commdlg.h>
#include <pdh.h>
#include <commctrl.h>
#include <wincodec.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <stdarg.h>

/* Log to izitemp.log next to the exe (started fresh each run, kept small). */
static wchar_t g_logPath[MAX_PATH];
static void Log(const char *fmt, ...)
{
    FILE *f;
    va_list ap;
    SYSTEMTIME t;
    if (!g_logPath[0]) return;
    f = _wfopen(g_logPath, L"a");
    if (!f) return;
    if (ftell(f) > 200000) { fclose(f); f = _wfopen(g_logPath, L"w"); if (!f) return; }
    GetLocalTime(&t);
    fprintf(f, "%02d:%02d:%02d  ", t.wHour, t.wMinute, t.wSecond);
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

#define W 480
#define H 480
#define CPU_SENSOR 2                 /* 3rd column in the firmware's list */
#define SHOW_ARCS 0
#define OUTLINE_GREY 12              /* outline colour (12,12,12): looks black, but isn't 0 */
#define OUTLINE 0                    /* black outline around the text, in pixels (0 = none) */
#define TMIN 0.0                     /* arc empty at this temperature */
#define TMAX 100.0                   /* arc full at this temperature */

/* Colours (r, g, b) */
static const int COL_BG[3]    = { 0, 0, 0 };
static const int COL_TRACK[3] = { 62, 62, 64 };
static const int COL_CPU[3]   = { 255, 96, 0 };      /* CPU arc, deep orange */
static const int COL_GPU[3]   = { 245, 150, 0 };     /* GPU arc, amber */
static const int COL_DOT[3]   = { 255, 122, 0 };     /* dots at top and bottom */
static const int COL_TEXT[3]  = { 255, 255, 255 };
static const int COL_LABEL[3] = { 255, 255, 255 };

/* ======================================================================== */
/* Serial port and protocol                                                  */
/* ======================================================================== */
static HANDLE        g_port = INVALID_HANDLE_VALUE;
static unsigned char g_seq;

static int FindPort(char *name, DWORD size)
{
    HKEY usb, dev, inst, params;
    char devName[256], instName[256];
    DWORD i, j, n;
    int found = 0;

    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Enum\\USB", 0,
                      KEY_READ, &usb) != ERROR_SUCCESS)
        return 0;
    for (i = 0; !found; i++) {
        n = sizeof devName;
        if (RegEnumKeyExA(usb, i, devName, &n, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
        if (_strnicmp(devName, "VID_1D6B&PID_0121", 17) != 0) continue;
        if (RegOpenKeyExA(usb, devName, 0, KEY_READ, &dev) != ERROR_SUCCESS) continue;
        for (j = 0; !found; j++) {
            n = sizeof instName;
            if (RegEnumKeyExA(dev, j, instName, &n, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
            if (RegOpenKeyExA(dev, instName, 0, KEY_READ, &inst) != ERROR_SUCCESS) continue;
            if (RegOpenKeyExA(inst, "Device Parameters", 0, KEY_READ, &params) == ERROR_SUCCESS) {
                DWORD type, len = size;
                if (RegQueryValueExA(params, "PortName", NULL, &type, (BYTE *)name, &len) == ERROR_SUCCESS &&
                    type == REG_SZ && _strnicmp(name, "COM", 3) == 0)
                    found = 1;
                RegCloseKey(params);
            }
            RegCloseKey(inst);
        }
        RegCloseKey(dev);
    }
    RegCloseKey(usb);
    return found;
}

static int OpenPort(const char *com)
{
    char path[64];
    DCB dcb;
    COMMTIMEOUTS to;

    snprintf(path, sizeof path, "\\\\.\\%s", com);
    g_port = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (g_port == INVALID_HANDLE_VALUE) return 0;
    memset(&dcb, 0, sizeof dcb);
    dcb.DCBlength = sizeof dcb;
    GetCommState(g_port, &dcb);
    dcb.BaudRate = 115200; dcb.ByteSize = 8; dcb.Parity = NOPARITY; dcb.StopBits = ONESTOPBIT;
    dcb.fBinary = TRUE; dcb.fDtrControl = DTR_CONTROL_ENABLE; dcb.fRtsControl = RTS_CONTROL_ENABLE;
    SetCommState(g_port, &dcb);
    memset(&to, 0, sizeof to);
    to.ReadIntervalTimeout = 50; to.ReadTotalTimeoutConstant = 500; to.WriteTotalTimeoutConstant = 10000;
    SetCommTimeouts(g_port, &to);
    PurgeComm(g_port, PURGE_RXCLEAR | PURGE_TXCLEAR);
    return 1;
}

static void ClosePort(void)
{
    if (g_port != INVALID_HANDLE_VALUE) CloseHandle(g_port);
    g_port = INVALID_HANDLE_VALUE;
}

static int WriteAll(const void *buf, DWORD len)
{
    DWORD done = 0;
    return WriteFile(g_port, buf, len, &done, NULL) && done == len;
}

static int ReadReply(char *reply, int size)
{
    DWORD got = 0;
    if (!ReadFile(g_port, reply, size - 1, &got, NULL)) got = 0;
    reply[got] = 0;
    return (int)got;
}

static int SendCmd(unsigned char cmd, DWORD len, int v10, int v11)
{
    unsigned char hdr[250];
    memset(hdr, 0, sizeof hdr);
    hdr[0] = cmd; hdr[1] = 0xEF; hdr[2] = 0x69;
    hdr[3] = (unsigned char)(len >> 24); hdr[4] = (unsigned char)(len >> 16);
    hdr[5] = (unsigned char)(len >> 8);  hdr[6] = (unsigned char)len;
    if (v10 >= 0) hdr[10] = (unsigned char)v10;
    if (v11 >= 0) hdr[11] = (unsigned char)v11;
    return WriteAll(hdr, sizeof hdr);
}

/* Payload in 250-byte blocks: 249 data bytes + one 0x00 filler. */
static int SendBlocks(const unsigned char *data, DWORD len)
{
    DWORD blocks = (len + 248) / 249, i;
    unsigned char *buf = (unsigned char *)calloc(blocks, 250);
    int ok;
    if (!buf) return 0;
    for (i = 0; i < blocks; i++) {
        DWORD n = len - i * 249 < 249 ? len - i * 249 : 249;
        memcpy(buf + i * 250, data + i * 249, n);
    }
    ok = WriteAll(buf, blocks * 250);
    free(buf);
    return ok;
}

/* Same as SendBlocks, but written in pieces of ~64 KB like the SPACE app does, so the
   cooler's buffer can keep up with the 900 KB overlay picture. */
static int SendBlocksChunked(const unsigned char *data, DWORD len)
{
    DWORD blocks = (len + 248) / 249, i, done = 0, total;
    unsigned char *buf = (unsigned char *)calloc(blocks, 250);
    int ok = 1;
    if (!buf) return 0;
    for (i = 0; i < blocks; i++) {
        DWORD n = len - i * 249 < 249 ? len - i * 249 : 249;
        memcpy(buf + i * 250, data + i * 249, n);
    }
    total = blocks * 250;
    while (ok && done < total) {
        DWORD n = total - done < 65500 ? total - done : 65500;      /* 262 blocks */
        ok = WriteAll(buf + done, n);
        done += n;
        Sleep(5);
    }
    free(buf);
    return ok;
}

static int Poll(char *reply, int size)
{
    if (!SendCmd(0xCF, 1, -1, -1)) return -1;
    return ReadReply(reply, size);
}

/* Pixel update: CC header (length, sequence at [13]) + payload blocks. */
static int SendUpdate(const unsigned char *payload, DWORD len)
{
    unsigned char hdr[250];
    memset(hdr, 0, sizeof hdr);
    hdr[0] = 0xCC; hdr[1] = 0xEF; hdr[2] = 0x69;
    hdr[3] = (unsigned char)(len >> 24); hdr[4] = (unsigned char)(len >> 16);
    hdr[5] = (unsigned char)(len >> 8);  hdr[6] = (unsigned char)len;
    hdr[13] = g_seq++;
    return WriteAll(hdr, sizeof hdr) && SendBlocks(payload, len);
}

/* The official app's startup handshake, as recorded. */
static int g_showArcs;                /* thin temperature arcs on the edge */
static int g_showPump;                /* pump speed under the readings, via PawnIO */
static int g_pumpFan = 1;             /* which fan input of the board's chip is the pump (1-6) */
static volatile LONG g_pumpRpm = -1;
static int g_measuring;               /* DrawReadings is drawing the centring template */
static int g_rotation;                /* 0-3: 0, 90, 180, 270 degrees clockwise */
static int g_brightness = 91;         /* 0-100, the SPACE app's slider (0x7B) */
static int g_screenOn = 1;
static int ScreenLevel(void) { return g_screenOn ? g_brightness : 0; }

/* Returns 1 when the cooler answered the hello (it is booted and listening). */
static int g_helloStuck;              /* last hello couldn't be sent (USB link jammed) */

static int g_videoNext;               /* a video will be started: keep the screen dark until it's complete */

static int Handshake(void)
{
    char reply[1100];
    unsigned char fill[250];
    {   /* hello with a short send limit: a jammed USB link can't even take it */
        COMMTIMEOUTS to, quick;
        int sent;
        GetCommTimeouts(g_port, &to);
        quick = to; quick.WriteTotalTimeoutConstant = 2000;
        SetCommTimeouts(g_port, &quick);
        /* Opening the port wakes the cooler, which lights its old picture: go dark
           first thing, before even the hello (ignored if it isn't listening yet). */
        if (g_videoNext) { SendCmd(0x7B, 1, 0, -1); Sleep(30); }
        sent = SendCmd(0x01, 1, 0xC5, 0xD3);
        SetCommTimeouts(g_port, &to);
        g_helloStuck = !sent;
        if (!sent) { Log("Hello: could not be sent"); return 0; }
    }
    ReadReply(reply, sizeof reply);
    if (!strstr(reply, "chs")) return 0;     /* still starting: Connect logs it once */
    Log("Hello: %s", reply);
    if (g_videoNext) { SendCmd(0x7B, 1, 0, -1); Sleep(60); }   /* dark before stopping: no frozen frame */
    SendCmd(0x79, 1, -1, -1);      Sleep(200);
    SendCmd(0x96, 1, -1, -1);      ReadReply(reply, sizeof reply);
    /* brightness; kept dark when a video is about to start (lit once it's complete) */
    SendCmd(0x7B, 1, g_videoNext ? 0 : ScreenLevel(), -1); Sleep(60);
    {   /* config: [13] = image flip, the cooler's own 180-degree turn */
        unsigned char hdr[250];
        memset(hdr, 0, sizeof hdr);
        hdr[0] = 0x7D; hdr[1] = 0xEF; hdr[2] = 0x69; hdr[6] = 5;
        hdr[10] = 120; hdr[13] = (unsigned char)(g_rotation >= 2);
        WriteAll(hdr, sizeof hdr);
        Sleep(190);
    }
    (void)fill;
    return 1;
}

/* Sent before every full picture (static C8 or video overlay CA). */
static void PrepFullAt(int level)
{
    unsigned char fill[250];
    SendCmd(0x86, 1, -1, -1);      Sleep(25);
    memset(fill, 0x2C, sizeof fill);
    WriteAll(fill, sizeof fill);   Sleep(20);
    SendCmd(0x7B, 1, level, -1);   Sleep(110);
}
static void PrepFull(void) { PrepFullAt(ScreenLevel()); }

/* ======================================================================== */
/* Frame buffers: B, G, R, A per pixel                                       */
/* ======================================================================== */
static unsigned char *g_fb;          /* GDI DIB, what we draw into */
static unsigned char  g_sent[W * H * 4];   /* what the cooler currently shows */
static unsigned char  g_alpha[W * H];      /* coverage of our drawing (0-255) */
static unsigned char  g_mask[W * H];       /* video mode: 1 = our pixel, 0 = video shows */
static unsigned char  g_sentMask[W * H];
static char           g_video[160];        /* video file on the cooler, "" = black background */
static HDC            g_dc;
static HBITMAP        g_bmp;
static int            g_textDarkLevel = 80;   /* "black" text grey level (DarkText= in the ini) */
#define TEXT_DARK g_textDarkLevel
static unsigned char  g_isText[W * H];
static int            g_textDark;          /* 1 = black text (bright video behind it) */
static HFONT          g_fontCpuName, g_fontGpuName;   /* name labels, shrunk to fit */
static HFONT          g_fontNum, g_fontLabel, g_fontDeg, g_fontWatt, g_fontNum1, g_fontNum2, g_fontDeg1, g_fontDeg2, g_fontPump;
static int            g_layout = 2;        /* 1 = temperatures, 2 = temperatures + power */
static int            g_showNames;         /* "9950X3D / RTX 5090" instead of "CPU / GPU" */
static wchar_t        g_cpuName[40] = L"CPU", g_gpuName[40] = L"GPU";
static volatile LONG  g_layoutDirty = 1;   /* re-measure the centring */
static int            g_offX, g_offY;
static int            g_cpuW = -1, g_gpuW = -1;

static int SendFull(void)
{
    char reply[1100];
    if (!SendCmd(0xC8, W * H * 4, -1, -1)) return 0;
    if (!SendBlocks(g_fb, W * H * 4)) return 0;
    ReadReply(reply, sizeof reply);
    memcpy(g_sent, g_fb, sizeof g_sent);
    g_seq = 0;
    return 1;
}

/* Send the pixels that differ from what the cooler shows, as runs per row.
   Large changes are split into messages of at most ~40 KB, each after a poll. */
static int SendChanges(void)
{
    static unsigned char buf[48 * 1024];
    char reply[1100];
    DWORD o = 0;
    int y, any = 0;

    for (y = 0; y < H; y++) {
        int x = 0;
        while (x < W) {
            const unsigned char *a = g_fb + (y * W + x) * 4, *b = g_sent + (y * W + x) * 4;
            int x0, n, k;
            if (a[0] == b[0] && a[1] == b[1] && a[2] == b[2]) { x++; continue; }
            x0 = x;
            while (x < W && x - x0 < 400) {
                a = g_fb + (y * W + x) * 4; b = g_sent + (y * W + x) * 4;
                if (a[0] == b[0] && a[1] == b[1] && a[2] == b[2]) break;
                x++;
            }
            n = x - x0;
            if (o + 5 + n * 3 + 2 > 40000) {          /* flush this message */
                buf[o++] = 0xEF; buf[o++] = 0x69;
                if (!SendUpdate(buf, o)) return 0;
                Poll(reply, sizeof reply);
                o = 0;
            }
            {
                DWORD off = (DWORD)y * W + x0;
                buf[o++] = (unsigned char)(off >> 16); buf[o++] = (unsigned char)(off >> 8);
                buf[o++] = (unsigned char)off;
                buf[o++] = (unsigned char)(n >> 8);    buf[o++] = (unsigned char)n;
                for (k = 0; k < n; k++) {
                    const unsigned char *p = g_fb + (y * W + x0 + k) * 4;
                    buf[o++] = p[0]; buf[o++] = p[1]; buf[o++] = p[2];
                }
            }
            any = 1;
        }
    }
    if (!any) {                       /* nothing changed: the app's 8-byte keep-alive */
        static const unsigned char keep[8] = { 0x80, 0, 0, 0, 0, 0, 0xEF, 0x69 };
        return SendUpdate(keep, sizeof keep);
    }
    buf[o++] = 0xEF; buf[o++] = 0x69;
    if (!SendUpdate(buf, o)) return 0;
    memcpy(g_sent, g_fb, sizeof g_sent);
    return 1;
}

/* ---- Video mode: the cooler plays an MP4 from its memory card and we draw on top ---- */

/* Commands that carry a file path: header [3-6] = path length, [7] = flag, path at [10]. */
static int SendPathCmd(unsigned char cmd, int flag, const char *path)
{
    unsigned char hdr[250];
    DWORD len = (DWORD)strlen(path);
    if (len > 230) return 0;
    memset(hdr, 0, sizeof hdr);
    hdr[0] = cmd; hdr[1] = 0xEF; hdr[2] = 0x69;
    hdr[3] = (unsigned char)(len >> 24); hdr[4] = (unsigned char)(len >> 16);
    hdr[5] = (unsigned char)(len >> 8);  hdr[6] = (unsigned char)len;
    hdr[7] = (unsigned char)flag;
    memcpy(hdr + 10, path, len);
    return WriteAll(hdr, sizeof hdr);
}

/* Delete your own uploaded videos from the cooler's card (never the built-in SPACE_xx
   files), except `keep` (a file name, or NULL). Each upload gets a new name, so without
   this the card slowly fills up until uploads are refused. 0x66 is the SPACE app's
   delete. */
static void DeleteOldVideos(const char *keep)
{
    static char list[32768];
    char *p, *q, name[128], path[200], reply[1100];
    int got = 0, n, deleted = 0;
    PurgeComm(g_port, PURGE_RXCLEAR);
    if (!SendPathCmd(0x65, 0, "/mnt/SDCARD/video/")) return;
    while (got < (int)sizeof list - 1 && (n = ReadReply(list + got, (int)sizeof list - got)) > 0) {
        int k;
        for (k = 0; k < n; k++) if (!list[got + k]) list[got + k] = ' ';
        got += n;
    }
    list[got] = 0;
    p = strstr(list, "file:");
    if (!p) return;
    p += 5;
    for (;;) {
        while (*p == ' ') p++;
        q = p;
        while (*q && *q != '/' && *q != ' ') q++;
        if (q == p) break;
        if (q - p < 120) {
            memcpy(name, p, q - p); name[q - p] = 0;
            if (_strnicmp(name, "SPACE_", 6) != 0 && (!keep || _stricmp(name, keep) != 0)) {
                snprintf(path, sizeof path, "/mnt/SDCARD/video/%s", name);
                PurgeComm(g_port, PURGE_RXCLEAR);
                SendPathCmd(0x66, 0, path);
                Sleep(150);
                ReadReply(reply, sizeof reply);
                deleted++;
            }
        }
        p = *q == '/' ? q + 1 : q;
    }
    if (deleted) Log("Removed %d old video(s) from the cooler", deleted);
}

/* If no video was named, use the newest-looking file of your own in /mnt/SDCARD/video/
   (anything that is not one of the built-in SPACE_xx.mp4 files). */
static void PickVideo(void)
{
    static char list[32768];
    char *p, *q;
    int got = 0, n;
    if (!SendPathCmd(0x65, 0, "/mnt/SDCARD/video/")) return;
    while (got < (int)sizeof list - 1 && (n = ReadReply(list + got, (int)sizeof list - got)) > 0) {
        int k;
        for (k = 0; k < n; k++) if (!list[got + k]) list[got + k] = ' ';   /* padding */
        got += n;
    }
    list[got] = 0;
    p = strstr(list, "file:");
    if (!p) return;
    p += 5;
    Log("Videos on the cooler: %s", p);
    for (;;) {
        while (*p == ' ') p++;
        q = p;
        while (*q && *q != '/' && *q != ' ') q++;
        if (q == p) break;
        if (_strnicmp(p, "SPACE_", 6) != 0 && q - p < 120)      /* the last one listed wins */
            snprintf(g_video, sizeof g_video, "/mnt/SDCARD/video/%.*s", (int)(q - p), p);
        if (*q != '/') break;
        p = q + 1;
    }
}

static int StartVideo(void)
{
    char reply[1100];
    SendPathCmd(0x6E, 0, g_video);        ReadReply(reply, sizeof reply);
    if (atoi(reply) <= 0) { Log("Video not found on the cooler: %s", g_video); return 0; }
    SendPathCmd(0x78, 1, g_video);        ReadReply(reply, sizeof reply);
    Log("Play %s: %s", g_video, reply[0] ? reply : "(no answer)");
    return strstr(reply, "play_video_success") != NULL;
}

/* D0: the mask of the overlay picture just sent (runs of 3-byte offset + 2-byte count,
   then EF 69), in the usual 250-byte blocks. Without it the cooler shows nothing. */
/* Area the two numbers (with outline) can ever cover. */
static int InNumberBox(int x, int y)
{
    if (g_rotation & 1) { int t = x; x = y; y = W - 1 - t; }   /* frame is turned 90 */
    if (y < 100 || y > 400) return 0;
    return x >= 20 && x <= 460;
}

static int SendMaskD0(void)
{
    static unsigned char buf[W * H * 5 / 2 + 16];
    DWORD o = 0;
    int y, x;
    #define IN_D0(x, y) (g_mask[(y) * W + (x)])
    for (y = 0; y < H; y++) {
        x = 0;
        while (x < W) {
            int x0;
            if (!IN_D0(x, y)) { x++; continue; }
            x0 = x;
            while (x < W && IN_D0(x, y)) x++;
            {
                DWORD off = (DWORD)y * W + x0, n = (DWORD)(x - x0);
                buf[o++] = (unsigned char)(off >> 16); buf[o++] = (unsigned char)(off >> 8);
                buf[o++] = (unsigned char)off;
                buf[o++] = (unsigned char)(n >> 8);    buf[o++] = (unsigned char)n;
            }
        }
    }
    #undef IN_D0
    buf[o++] = 0xEF; buf[o++] = 0x69;
    return SendCmd(0xD0, o, -1, -1) && SendBlocks(buf, o);
}



/* Full overlay (CA): B, G, R, A per pixel; alpha 0 = the video shows through. */
static int SendOverlayFull(void)
{
    static unsigned char buf[W * H * 4];
    char reply[1100];
    int i;
    PrepFull();
    /* Like the SPACE app: soft edges (real coverage as alpha), fully transparent pixels
       all zero. */
    for (i = 0; i < W * H; i++) {
        unsigned char a = g_mask[i] ? g_alpha[i] : 0;
        /* The cooler seems to fix each pixel's transparency with this picture; later
           updates only change colours and the mask. So the whole area where the numbers
           can be drawn gets full alpha here, and the mask decides what is shown. */
        if (InNumberBox(i % W, i / W)) a = 255;
        if (a) { memcpy(buf + i * 4, g_fb + i * 4, 3); buf[i * 4 + 3] = a; }
        else memset(buf + i * 4, 0, 4);
    }
    if (!SendCmd(0xCA, W * H * 4, -1, -1) || !SendBlocksChunked(buf, W * H * 4)) return 0;
    if (!SendMaskD0()) return 0;              /* the SPACE app always follows CA with D0 */
    ReadReply(reply, sizeof reply);
    memcpy(g_sent, g_fb, sizeof g_sent);
    memcpy(g_sentMask, g_mask, sizeof g_sentMask);
    g_seq = 0;
    return 1;
}

/* Overlay update (CC), as the SPACE app sends it:
     1. pixel records for our pixels that changed (usual format: 3-byte offset, 2-byte count,
        count x B,G,R; or 0x800000|offset + one B,G,R). With no changes, the single
        record 80 00 00 00 00 00 instead.
     2. the whole mask: every run of our pixels as 3-byte offset + 2-byte count, no colours.
        Its byte length goes in header [15-17].
     3. EF 69. */

static void PutRun(unsigned char *buf, DWORD *o, DWORD off, DWORD n)
{
    buf[(*o)++] = (unsigned char)(off >> 16); buf[(*o)++] = (unsigned char)(off >> 8);
    buf[(*o)++] = (unsigned char)off;
    buf[(*o)++] = (unsigned char)(n >> 8);    buf[(*o)++] = (unsigned char)n;
}

static int SendOverlayChanges(void)
{
    static unsigned char buf[W * H * 3 + 131072];
    unsigned char hdr[250];
    DWORD o = 0, maskStart, maskLen;
    int y, x, k;

    for (y = 0; y < H; y++) {
        x = 0;
        while (x < W) {
            int x0;
            #define CHANGED(i) (g_mask[i] && (!g_sentMask[i] || memcmp(g_fb + (i) * 4, g_sent + (i) * 4, 3)))
            if (!CHANGED(y * W + x)) { x++; continue; }
            x0 = x;
            while (x < W && x - x0 < 400 && CHANGED(y * W + x)) x++;
            #undef CHANGED
            PutRun(buf, &o, (DWORD)y * W + x0, (DWORD)(x - x0));
            for (k = x0; k < x; k++) {
                const unsigned char *p = g_fb + (y * W + k) * 4;
                buf[o++] = p[0]; buf[o++] = p[1]; buf[o++] = p[2];
            }
        }
    }
    if (o == 0) { memset(buf, 0, 6); buf[0] = 0x80; o = 6; }

    maskStart = o;
    for (y = 0; y < H; y++) {
        x = 0;
        while (x < W) {
            int x0;
            if (!g_mask[y * W + x]) { x++; continue; }
            x0 = x;
            while (x < W && g_mask[y * W + x]) x++;
            PutRun(buf, &o, (DWORD)y * W + x0, (DWORD)(x - x0));
        }
    }
    maskLen = o - maskStart;
    buf[o++] = 0xEF; buf[o++] = 0x69;

    memset(hdr, 0, sizeof hdr);
    hdr[0] = 0xCC; hdr[1] = 0xEF; hdr[2] = 0x69;
    hdr[3] = (unsigned char)(o >> 24); hdr[4] = (unsigned char)(o >> 16);
    hdr[5] = (unsigned char)(o >> 8);  hdr[6] = (unsigned char)o;
    hdr[13] = g_seq++;
    hdr[15] = (unsigned char)(maskLen >> 16); hdr[16] = (unsigned char)(maskLen >> 8);
    hdr[17] = (unsigned char)maskLen;
    if (!WriteAll(hdr, sizeof hdr) || !SendBlocks(buf, o)) return 0;
    memcpy(g_sent, g_fb, sizeof g_sent);
    memcpy(g_sentMask, g_mask, sizeof g_sentMask);
    return 1;
}

/* ======================================================================== */
/* Drawing                                                                   */
/* ======================================================================== */
static void Blend(int x, int y, const int c[3], double a)
{
    unsigned char *p;
    if (x < 0 || y < 0 || x >= W || y >= H || a <= 0) return;
    if (a > 1) a = 1;
    p = g_fb + (y * W + x) * 4;
    if (a * 255 > g_alpha[y * W + x]) g_alpha[y * W + x] = (unsigned char)(a * 255 + 0.5);
    p[0] = (unsigned char)(p[0] + (c[2] - p[0]) * a);
    p[1] = (unsigned char)(p[1] + (c[1] - p[1]) * a);
    p[2] = (unsigned char)(p[2] + (c[0] - p[2]) * a);
}

/* Angles in degrees, clockwise from the top. Draws an arc of radius rc and
   thickness th from angle a0 to a1 (a0 < a1), with rounded ends, anti-aliased. */
static void DrawArc(double a0, double a1, double rc, double th, const int c[3])
{
    const double cx = 239.5, cy = 239.5, hw = th / 2;
    double ex0 = cx + rc * sin(a0 * M_PI / 180), ey0 = cy - rc * cos(a0 * M_PI / 180);
    double ex1 = cx + rc * sin(a1 * M_PI / 180), ey1 = cy - rc * cos(a1 * M_PI / 180);
    int x, y;
    if (a1 <= a0) return;
    for (y = 0; y < H; y++) for (x = 0; x < W; x++) {
        double dx = x - cx, dy = y - cy, r = sqrt(dx * dx + dy * dy), d, ang;
        if (fabs(r - rc) > hw + 1.5 &&
            hypot(x - ex0, y - ey0) > hw + 1.5 && hypot(x - ex1, y - ey1) > hw + 1.5) continue;
        ang = atan2(dx, -dy) * 180 / M_PI;
        if (ang < 0) ang += 360;
        if (ang >= a0 && ang <= a1) d = fabs(r - rc);
        else {
            double d0 = hypot(x - ex0, y - ey0), d1 = hypot(x - ex1, y - ey1);
            d = d0 < d1 ? d0 : d1;
        }
        Blend(x, y, c, hw + 0.5 - d);
    }
}

static void Dot(double x0, double y0, double rad, const int c[3])
{
    int x, y;
    for (y = (int)(y0 - rad - 2); y <= (int)(y0 + rad + 2); y++)
        for (x = (int)(x0 - rad - 2); x <= (int)(x0 + rad + 2); x++)
            Blend(x, y, c, rad + 0.5 - hypot(x - x0, y - y0));
}

/* Number centred on cx with a small raised degree sign; baseline at y = base. */
static void DrawTemp(int t, int cx, int base, int degUp)
{
    wchar_t s[8];
    SIZE n, d;
    int x;
    if (t > 0) swprintf(s, 8, L"%d", t); else wcscpy(s, L"--");
    SetBkMode(g_dc, TRANSPARENT);
    SetTextColor(g_dc, RGB(COL_TEXT[0], COL_TEXT[1], COL_TEXT[2]));
    SetTextAlign(g_dc, TA_LEFT | TA_BASELINE);
    SelectObject(g_dc, g_fontNum);  GetTextExtentPoint32W(g_dc, s, (int)wcslen(s), &n);
    SelectObject(g_dc, g_fontDeg);  GetTextExtentPoint32W(g_dc, L"\x00B0", 1, &d);
    if (t <= 0) d.cx = 0;
    x = cx - (n.cx + 3 + d.cx) / 2;
    SelectObject(g_dc, g_fontNum);  TextOutW(g_dc, x, base, s, (int)wcslen(s));
    if (t > 0) { SelectObject(g_dc, g_fontDeg); TextOutW(g_dc, x + n.cx + 3, base - degUp, L"\x00B0", 1); }
    SetTextAlign(g_dc, TA_LEFT | TA_TOP);
}

static void DrawLabel(const wchar_t *s, HFONT font, int cx, int top, const int c[3])
{
    RECT rc;
    SelectObject(g_dc, font);
    SetTextColor(g_dc, RGB(c[0], c[1], c[2]));
    SetBkMode(g_dc, TRANSPARENT);
    rc.left = cx - 150; rc.right = cx + 150; rc.top = top; rc.bottom = top + 200;
    DrawTextW(g_dc, s, -1, &rc, DT_CENTER | DT_TOP | DT_SINGLELINE | DT_NOPREFIX | DT_NOCLIP);
}

/* Layout 1: labels + big temperatures. Layout 2: labels + temperatures + watts. */
static void DrawReadings(int cpu, int gpu, int cpuW, int gpuW, int dx, int dy)
{
    const wchar_t *l1 = g_showNames ? g_cpuName : L"CPU", *l2 = g_showNames ? g_gpuName : L"GPU";
    int c1 = 147 + dx, c2 = 333 + dx;
    /* Layout 2: names a bit higher above the temperatures, the whole block centred;
       the pump line goes under the watts (the centring below takes it in). */
    int pump = g_showPump ? (g_measuring ? 8888 : (int)g_pumpRpm) : -1;
    int ly = g_layout == 1 ? 148 : 133;
    DrawLabel(l1, g_showNames && g_fontCpuName ? g_fontCpuName : g_fontLabel, c1, ly + dy, COL_LABEL);
    DrawLabel(l2, g_showNames && g_fontGpuName ? g_fontGpuName : g_fontLabel, c2, ly + dy, COL_LABEL);
    if (g_layout == 1) {
        g_fontNum = g_fontNum1;
        g_fontDeg = g_fontDeg1;
        DrawTemp(cpu, c1, 302 + dy, 54);
        DrawTemp(gpu, c2, 302 + dy, 54);
        if (pump >= 0) {
            wchar_t p[32];
            swprintf(p, 32, L"%d RPM", pump);
            DrawLabel(p, g_fontPump, 240 + dx, 320 + dy, COL_LABEL);
        }
    }
    else {
        wchar_t w[16];
        g_fontNum = g_fontNum2;
        g_fontDeg = g_fontDeg2;
        DrawTemp(cpu, c1, 263 + dy, 40);
        DrawTemp(gpu, c2, 263 + dy, 40);
        if (cpuW >= 0) { swprintf(w, 16, L"%d W", cpuW); DrawLabel(w, g_fontWatt, c1, 279 + dy, COL_LABEL); }
        if (gpuW >= 0) { swprintf(w, 16, L"%d W", gpuW); DrawLabel(w, g_fontWatt, c2, 279 + dy, COL_LABEL); }
        if (pump >= 0) {
            wchar_t p[32];
            swprintf(p, 32, L"%d RPM", pump);
            DrawLabel(p, g_fontPump, 240 + dx, 356 + dy, COL_LABEL);
        }
    }
}

static double Fill(int t)
{
    double f = (t - TMIN) / (TMAX - TMIN);
    return f < 0 ? 0 : f > 1 ? 1 : f;
}

/* Turn the finished frame 90 degrees clockwise (the cooler's own flip adds the 180). */
static void RotateFrame90(void)
{
    static unsigned char fb[W * H * 4], al[W * H], mk[W * H];
    int x, y;
    for (y = 0; y < H; y++) for (x = 0; x < W; x++) {
        int d = y * W + x, s = (W - 1 - x) * W + y;          /* dest(x,y) = src(y, W-1-x) */
        memcpy(fb + d * 4, g_fb + s * 4, 4);
        al[d] = g_alpha[s];
        mk[d] = g_mask[s];
    }
    memcpy(g_fb, fb, sizeof fb);
    memcpy(g_alpha, al, sizeof al);
    memcpy(g_mask, mk, sizeof mk);
}

/* Like the SPACE orange theme: both arcs start at the bottom dot; CPU climbs the left
   side, GPU the right side, towards the top dot. Angles clockwise from the top. */
static void Render(int cpu, int gpu)
{
    const double R = 208, TH = 28;
    int i;
    for (i = 0; i < W * H; i++) {
        g_fb[i * 4] = (unsigned char)COL_BG[2]; g_fb[i * 4 + 1] = (unsigned char)COL_BG[1];
        g_fb[i * 4 + 2] = (unsigned char)COL_BG[0]; g_fb[i * 4 + 3] = 255;
    }
    memset(g_alpha, 0, sizeof g_alpha);
    GdiFlush();
    (void)R; (void)TH;

    /* Text block, centred on the screen. The centring is measured once on a template
       with the widest values (88°, 888 W) so the block doesn't jump as numbers change. */
    if (g_layoutDirty) {
        int x, y, x0 = W, y0 = H, x1 = -1, y1 = -1;
        InterlockedExchange(&g_layoutDirty, 0);
        g_measuring = 1;
        DrawReadings(88, 88, 888, 888, 0, 0);
        g_measuring = 0;
        GdiFlush();
        for (y = 0; y < H; y++) for (x = 0; x < W; x++) {
            const unsigned char *p = g_fb + (y * W + x) * 4;
            if (p[0] | p[1] | p[2]) {
                if (x < x0) x0 = x;
                if (x > x1) x1 = x;
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
            }
        }
        g_offX = x1 >= 0 ? (W - 1 - x1 - x0) / 2 : 0;
        g_offY = y1 >= 0 ? (H - 1 - y1 - y0) / 2 : 0;
        for (i = 0; i < W * H; i++) {
            g_fb[i * 4] = (unsigned char)COL_BG[2]; g_fb[i * 4 + 1] = (unsigned char)COL_BG[1];
            g_fb[i * 4 + 2] = (unsigned char)COL_BG[0];
        }
        GdiFlush();
    }
    /* Arcs after the centring measurement, so they don't shift the text. */
    if (g_showArcs) {
        /* Thin arcs on the screen's edge, both starting at the bottom: CPU up the left,
           GPU up the right; length = temperature from 1 to 100. */
        const double ER = 230, ETH = 14;     /* outer edge stays at 237 px */
        if (cpu > 0) DrawArc(194, 194 + 152 * Fill(cpu) + 0.001, ER, ETH, COL_CPU);
        if (gpu > 0) DrawArc(166 - 152 * Fill(gpu) - 0.001, 166, ER, ETH, COL_GPU);
    }
    DrawReadings(cpu, gpu, g_cpuW, g_gpuW, g_offX, g_offY);
    GdiFlush();
    /* Text is drawn white on black, so its brightness is its coverage. A black outline
       (OUTLINE px) goes around it: the coverage, widened, becomes the overlay's alpha.
       The pixel itself stays as drawn (white text on black), which is the text over the
       black outline. */
    {
        static unsigned char cov[W * H], wide[W * H];
        int x, y, dx, dy;
        for (i = 0; i < W * H; i++) {
            const unsigned char *p = g_fb + i * 4;
            unsigned char m = p[0] > p[1] ? p[0] : p[1];
            if (p[2] > m) m = p[2];
            cov[i] = g_alpha[i] ? 0 : m;      /* shapes (arcs) have their own alpha */
            g_isText[i] = cov[i] != 0;
        }
        memcpy(wide, cov, sizeof wide);
        for (y = 0; y < H; y++) for (x = 0; x < W; x++) {
            unsigned char c = cov[y * W + x];
            if (!c) continue;
            for (dy = -OUTLINE; dy <= OUTLINE; dy++) for (dx = -OUTLINE; dx <= OUTLINE; dx++) {
                int xx = x + dx, yy = y + dy;
                if (dx * dx + dy * dy > OUTLINE * OUTLINE + OUTLINE) continue;
                if (xx < 0 || yy < 0 || xx >= W || yy >= H) continue;
                if (wide[yy * W + xx] < c) wide[yy * W + xx] = c;
            }
        }
        for (i = 0; i < W * H; i++) {
            if (g_alpha[i]) continue;
            {
                int a = cov[i] + wide[i] * (255 - cov[i]) / 255;   /* text over outline */
                int k;
                unsigned char *p = g_fb + i * 4;
                if (a > 255) a = 255;
                g_alpha[i] = (unsigned char)a;
                /* Outline colour: almost black. Pure black seems to count as "transparent"
                   in the cooler's updates. Pixel = text + outline part, premultiplied. */
                for (k = 0; k < 3; k++) {
                    int v = p[k] + (a - cov[i]) * OUTLINE_GREY / 255;
                    p[k] = (unsigned char)(v > 255 ? 255 : v);
                }
                /* Dark text for bright videos: same coverage, near-black colour. */
                if (g_textDark && cov[i] && g_video[0])
                    for (k = 0; k < 3; k++) p[k] = (unsigned char)(TEXT_DARK * cov[i] / 255);
            }
        }
    }
    for (i = 0; i < W * H; i++) {
        unsigned char *p = g_fb + i * 4;
        p[3] = 255;
        /* Video mode: a pixel is ours when at least half covered; edge pixels get their
           full colour back (drawn on black they would leave a dark fringe on the video). */
        g_mask[i] = g_alpha[i] > 15;          /* the SPACE app's threshold */
        if (g_video[0] && g_mask[i] && g_alpha[i] < 255) {
            int k;
            for (k = 0; k < 3; k++) {
                int v = p[k] * 255 / g_alpha[i];
                p[k] = (unsigned char)(v > 255 ? 255 : v);
            }
        }
        /* Dark text: every pixel exactly the dark level (edges come from alpha only), so
           rounding can't push pixels under the cooler's "see-through" threshold. */
        if (g_video[0] && g_textDark && g_mask[i] && g_isText[i])
            p[0] = p[1] = p[2] = (unsigned char)g_textDarkLevel;
    }
    if (g_rotation & 1) RotateFrame90();
}

static int InitDraw(void)
{
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H;   /* top-down */
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    g_dc = CreateCompatibleDC(NULL);
    g_bmp = CreateDIBSection(g_dc, &bi, DIB_RGB_COLORS, (void **)&g_fb, NULL, 0);
    if (!g_bmp) return 0;
    SelectObject(g_dc, g_bmp);
    /* Bahnschrift ships with Windows 10/11 and is close to the SPACE theme's font. */
    /* Thin (regular weight) temperatures: bigger in layout 1, which has no watts. */
    g_fontNum1 = CreateFontW(-126, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS,
                             CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Bahnschrift");
    g_fontNum2 = CreateFontW(-92, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS,
                             CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Bahnschrift");
    g_fontNum = g_fontNum2;
    g_fontDeg1 = CreateFontW(-48, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS,
                             CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Bahnschrift");
    g_fontDeg2 = CreateFontW(-40, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS,
                             CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Bahnschrift");
    g_fontDeg = g_fontDeg2;
    g_fontWatt = CreateFontW(-66, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS,
                             CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Bahnschrift");
    g_fontPump = CreateFontW(-56, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS,
                             CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Bahnschrift");
    g_fontLabel = CreateFontW(-34, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS,
                              CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Bahnschrift");
    return 1;
}

/* ======================================================================== */
/* Sensors                                                                   */
/* ======================================================================== */
/* CPU: Gigabyte firmware, GSA1_ACPIMethod.ZFCGetCurrentTemp(id). Read-only. */
static IWbemServices    *g_wmi;
static IWbemClassObject *g_inParams;
static BSTR              g_wmiPath, g_wmiMethod;

static int InitCpuSensor(void)
{
    IWbemLocator *loc = NULL;
    IWbemClassObject *cls = NULL, *inDef = NULL, *obj = NULL;
    IEnumWbemClassObject *en = NULL;
    BSTR ns, lang, query, clsName;
    VARIANT v;
    ULONG got = 0;
    HRESULT hr;

    CoInitializeSecurity(NULL, -1, NULL, NULL, RPC_C_AUTHN_LEVEL_DEFAULT,
                         RPC_C_IMP_LEVEL_IMPERSONATE, NULL, EOAC_NONE, NULL);
    hr = CoCreateInstance(&CLSID_WbemLocator, NULL, CLSCTX_INPROC_SERVER, &IID_IWbemLocator, (void **)&loc);
    if (FAILED(hr)) return 0;
    ns = SysAllocString(L"ROOT\\WMI");
    hr = IWbemLocator_ConnectServer(loc, ns, NULL, NULL, NULL, 0, NULL, NULL, &g_wmi);
    SysFreeString(ns);
    IWbemLocator_Release(loc);
    if (FAILED(hr)) return 0;
    CoSetProxyBlanket((IUnknown *)g_wmi, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, NULL,
                      RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, NULL, EOAC_NONE);

    /* The object path of the (single) GSA1_ACPIMethod instance. */
    lang = SysAllocString(L"WQL");
    query = SysAllocString(L"SELECT * FROM GSA1_ACPIMethod");
    hr = IWbemServices_ExecQuery(g_wmi, lang, query,
                                 WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, NULL, &en);
    SysFreeString(lang); SysFreeString(query);
    if (FAILED(hr)) return 0;
    IEnumWbemClassObject_Next(en, WBEM_INFINITE, 1, &obj, &got);
    IEnumWbemClassObject_Release(en);
    if (!got) return 0;
    VariantInit(&v);
    IWbemClassObject_Get(obj, L"__PATH", 0, &v, NULL, NULL);
    g_wmiPath = SysAllocString(V_BSTR(&v));
    VariantClear(&v);
    IWbemClassObject_Release(obj);

    clsName = SysAllocString(L"GSA1_ACPIMethod");
    hr = IWbemServices_GetObject(g_wmi, clsName, 0, NULL, &cls, NULL);
    SysFreeString(clsName);
    if (FAILED(hr)) return 0;
    hr = IWbemClassObject_GetMethod(cls, L"ZFCGetCurrentTemp", 0, &inDef, NULL);
    if (FAILED(hr) || !inDef) return 0;
    IWbemClassObject_SpawnInstance(inDef, 0, &g_inParams);
    IWbemClassObject_Release(inDef);
    IWbemClassObject_Release(cls);
    g_wmiMethod = SysAllocString(L"ZFCGetCurrentTemp");
    return g_inParams != NULL;
}

static int ReadCpuTemp(void)
{
    IWbemClassObject *out = NULL;
    VARIANT v;
    int t = -1;
    if (!g_inParams) return -1;
    VariantInit(&v);
    V_VT(&v) = VT_UI1; V_UI1(&v) = CPU_SENSOR;
    IWbemClassObject_Put(g_inParams, L"id", 0, &v, 0);
    if (FAILED(IWbemServices_ExecMethod(g_wmi, g_wmiPath, g_wmiMethod, 0, NULL, g_inParams, &out, NULL)) || !out)
        return -1;
    VariantInit(&v);
    if (SUCCEEDED(IWbemClassObject_Get(out, L"value", 0, &v, NULL, NULL)) &&
        SUCCEEDED(VariantChangeType(&v, &v, 0, VT_I4)))
        t = V_I4(&v);
    VariantClear(&v);
    IWbemClassObject_Release(out);
    return (t > 0 && t < 150) ? t : -1;
}

/* GPU: NVIDIA NVML. */
typedef int (*NvmlInitFn)(void);
typedef int (*NvmlHandleFn)(unsigned int, void **);
typedef int (*NvmlTempFn)(void *, int, unsigned int *);
static NvmlTempFn g_nvmlTemp;
typedef int (*NvmlPowerFn)(void *, unsigned int *);
static NvmlPowerFn g_nvmlPower;
static void      *g_gpu;

static int InitGpuSensor(void)
{
    HMODULE m = LoadLibraryA("nvml.dll");
    NvmlInitFn init;
    NvmlHandleFn handle;
    if (!m) m = LoadLibraryA("C:\\Program Files\\NVIDIA Corporation\\NVSMI\\nvml.dll");
    if (!m) return 0;
    init   = (NvmlInitFn)(void (*)(void))GetProcAddress(m, "nvmlInit_v2");
    handle = (NvmlHandleFn)(void (*)(void))GetProcAddress(m, "nvmlDeviceGetHandleByIndex_v2");
    g_nvmlTemp = (NvmlTempFn)(void (*)(void))GetProcAddress(m, "nvmlDeviceGetTemperature");
    g_nvmlPower = (NvmlPowerFn)(void (*)(void))GetProcAddress(m, "nvmlDeviceGetPowerUsage");
    if (!init || !handle || !g_nvmlTemp) return 0;
    if (init() != 0 || handle(0, &g_gpu) != 0) return 0;
    return 1;
}

/* GPU board power in watts (NVML reports milliwatts). */
static int ReadGpuPower(void)
{
    unsigned int mw = 0;
    if (!g_gpu || !g_nvmlPower || g_nvmlPower(g_gpu, &mw) != 0) return -1;
    return (int)((mw + 500) / 1000);
}

/* ======================================================================== */
/* Pump / fan speeds: the board's Super I/O chip, read through the PawnIO driver
   and its signed LpcIO module (built into the exe as a resource). Read-only use:
   only the chip's configuration and its fan counters are read. */
typedef HRESULT (WINAPI *PioOpenFn)(HANDLE *);
typedef HRESULT (WINAPI *PioLoadFn)(HANDLE, const unsigned char *, SIZE_T);
typedef HRESULT (WINAPI *PioExecFn)(HANDLE, const char *, const ULONG64 *, SIZE_T, ULONG64 *, SIZE_T, SIZE_T *);
typedef HRESULT (WINAPI *PioCloseFn)(HANDLE);
static PioOpenFn  g_pioOpen;
static PioLoadFn  g_pioLoad;
static PioExecFn  g_pioExec;
static PioCloseFn g_pioClose;
static int        g_pioState;            /* 0 not tried, 1 ready, -1 PawnIO missing, -2 other error */
static HANDLE     g_isaMutex;            /* shared with other monitoring tools */

/* One PawnIO handle per chip: the module keeps the chip's slot and the ports it may
   use (found once, while the chip is in configuration mode) per handle. */
typedef struct { HANDLE h; unsigned id; unsigned base; } SioChip;
static SioChip g_sio[2];
static int     g_nsio;

static int PioOut(HANDLE h, unsigned port, unsigned val)
{
    ULONG64 in[2] = { port, val };
    SIZE_T n = 0;
    return SUCCEEDED(g_pioExec(h, "ioctl_pio_outb", in, 2, NULL, 0, &n));
}
static int PioIn(HANDLE h, unsigned port)
{
    ULONG64 in[1] = { port }, out[1] = { 0 };
    SIZE_T n = 0;
    if (FAILED(g_pioExec(h, "ioctl_pio_inb", in, 1, out, 1, &n))) return -1;
    return (int)(out[0] & 0xFF);
}
static int SioIn(HANDLE h, unsigned reg)
{
    ULONG64 in[1] = { reg }, out[1] = { 0 };
    SIZE_T n = 0;
    if (FAILED(g_pioExec(h, "ioctl_superio_inb", in, 1, out, 1, &n))) return -1;
    return (int)(out[0] & 0xFF);
}
static int SioOut(HANDLE h, unsigned reg, unsigned val)
{
    ULONG64 in[2] = { reg, val };
    SIZE_T n = 0;
    return SUCCEEDED(g_pioExec(h, "ioctl_superio_outb", in, 2, NULL, 0, &n));
}
static int IsaLock(void)
{
    if (!g_isaMutex) g_isaMutex = CreateMutexW(NULL, FALSE, L"Global\\Access_ISABUS.HTP.Method");
    if (!g_isaMutex) return 1;
    return WaitForSingleObject(g_isaMutex, 200) != WAIT_TIMEOUT;
}
static void IsaUnlock(void) { if (g_isaMutex) ReleaseMutex(g_isaMutex); }

/* Load PawnIO and the LpcIO module, find ITE chips at 0x2E and 0x4E. */
static int InitFanSensor(void)
{
    HMODULE lib;
    HRSRC r;
    HGLOBAL g;
    const unsigned char *mod;
    DWORD modSize;
    int slot;
    if (g_pioState) return g_pioState == 1;
    lib = LoadLibraryW(L"C:\\Program Files\\PawnIO\\PawnIOLib.dll");
    if (!lib) lib = LoadLibraryW(L"PawnIOLib.dll");
    if (!lib) { g_pioState = -1; Log("Fans: PawnIO is not installed"); return 0; }
    g_pioOpen  = (PioOpenFn)(void (*)(void))GetProcAddress(lib, "pawnio_open");
    g_pioLoad  = (PioLoadFn)(void (*)(void))GetProcAddress(lib, "pawnio_load");
    g_pioExec  = (PioExecFn)(void (*)(void))GetProcAddress(lib, "pawnio_execute");
    g_pioClose = (PioCloseFn)(void (*)(void))GetProcAddress(lib, "pawnio_close");
    r = FindResourceW(NULL, MAKEINTRESOURCEW(2), MAKEINTRESOURCEW(10) /* RT_RCDATA */);
    g = r ? LoadResource(NULL, r) : NULL;
    if (!g_pioOpen || !g_pioLoad || !g_pioExec || !g_pioClose || !g) {
        g_pioState = -2; Log("Fans: PawnIO library or module incomplete"); return 0;
    }
    mod = (const unsigned char *)LockResource(g);
    modSize = SizeofResource(NULL, r);
    if (!IsaLock()) Log("Fans: chip busy");
    for (slot = 0; slot < 2; slot++) {
        ULONG64 in[1] = { (ULONG64)slot };
        SIZE_T n = 0;
        unsigned idx = slot ? 0x4E : 0x2E, id, base;
        HANDLE h = NULL;
        HRESULT hr = g_pioOpen(&h);
        if (FAILED(hr)) { Log("Fans: cannot open the PawnIO driver (%08lX)", (unsigned long)hr); g_pioState = -1; break; }
        hr = g_pioLoad(h, mod, modSize);
        if (FAILED(hr)) { Log("Fans: PawnIO refused the LpcIO module (%08lX)", (unsigned long)hr); g_pioClose(h); break; }
        if (FAILED(g_pioExec(h, "ioctl_select_slot", in, 1, NULL, 0, &n))) { g_pioClose(h); continue; }
        /* ITE configuration mode */
        PioOut(h, idx, 0x87); PioOut(h, idx, 0x01); PioOut(h, idx, 0x55); PioOut(h, idx, slot ? 0xAA : 0x55);
        id = ((unsigned)SioIn(h, 0x20) << 8) | (unsigned)(SioIn(h, 0x21) & 0xFF);
        if ((id >> 8) != 0x86 && (id >> 8) != 0x87) {
            Log("Fans: no ITE chip at %X (id %04X)", idx, id);
            g_pioClose(h);
            continue;
        }
        SioOut(h, 0x07, 0x04);                    /* environment controller */
        base = ((unsigned)SioIn(h, 0x60) << 8) | (unsigned)(SioIn(h, 0x61) & 0xFF);
        g_pioExec(h, "ioctl_find_bars", NULL, 0, NULL, 0, &n);
        SioOut(h, 0x02, 0x02);                    /* leave configuration mode */
        Log("Fans: ITE %04X at %X, monitor at %X", id, idx, base);
        if (base && base != 0xFFFF && g_nsio < 2) {
            g_sio[g_nsio].h = h; g_sio[g_nsio].id = id; g_sio[g_nsio].base = base; g_nsio++;
        } else g_pioClose(h);
    }
    IsaUnlock();
    if (g_pioState != -1) g_pioState = g_nsio ? 1 : -2;
    return g_nsio > 0;
}

/* RPM of fan input i (0..5) on chip c, 0 if stopped / not connected, -1 on error. */
static int ReadFanRpm(int c, int i)
{
    static const unsigned char lo[6] = { 0x0D, 0x0E, 0x0F, 0x80, 0x82, 0x4C };
    static const unsigned char hi[6] = { 0x18, 0x19, 0x1A, 0x81, 0x83, 0x4D };
    unsigned base, count;
    HANDLE h;
    int a, b;
    if (g_pioState != 1 || c >= g_nsio || i < 0 || i > 5) return -1;
    base = g_sio[c].base; h = g_sio[c].h;
    if (!IsaLock()) return -1;
    PioOut(h, base + 5, lo[i]); a = PioIn(h, base + 6);
    PioOut(h, base + 5, hi[i]); b = PioIn(h, base + 6);
    IsaUnlock();
    if (a < 0 || b < 0) return -1;
    count = (unsigned)a | ((unsigned)b << 8);
    if (count == 0 || count >= 0xFFFF) return 0;
    return (int)(1350000u / (count * 2u));
}

/* Test: log every fan input once. */
static void LogAllFans(void)
{
    int c, i;
    for (c = 0; c < g_nsio; c++) {
        char line[200];
        int len = snprintf(line, sizeof line, "Fans on %04X:", g_sio[c].id);
        for (i = 0; i < 6; i++) len += snprintf(line + len, sizeof line - len, "  %d: %d rpm", i + 1, ReadFanRpm(c, i));
        Log("%s", line);
    }
}

/* CPU package power: Windows' own RAPL counter, "\Energy Meter(RAPL_Package0_PKG)\Power"
   (milliwatts). No driver needed. */
static PDH_HQUERY   g_pdhQuery;
static PDH_HCOUNTER g_pdhCpuPower;

static int InitCpuPower(void)
{
    if (PdhOpenQueryW(NULL, 0, &g_pdhQuery) != ERROR_SUCCESS) return 0;
    if (PdhAddEnglishCounterW(g_pdhQuery, L"\\Energy Meter(RAPL_Package0_PKG)\\Power", 0, &g_pdhCpuPower) != ERROR_SUCCESS) {
        PdhCloseQuery(g_pdhQuery); g_pdhQuery = NULL; return 0;
    }
    PdhCollectQueryData(g_pdhQuery);
    return 1;
}

static int ReadCpuPower(void)
{
    PDH_FMT_COUNTERVALUE v;
    if (!g_pdhQuery || PdhCollectQueryData(g_pdhQuery) != ERROR_SUCCESS) return -1;
    if (PdhGetFormattedCounterValue(g_pdhCpuPower, PDH_FMT_DOUBLE, NULL, &v) != ERROR_SUCCESS) return -1;
    if (v.doubleValue < 0 || v.doubleValue > 1000000) return -1;
    return (int)(v.doubleValue / 1000 + 0.5);
}

/* Label font for a name: the normal size, or smaller until it fits its half of the screen. */
static HFONT FitLabelFont(const wchar_t *name)
{
    int size;
    for (size = 34; size >= 18; size -= 2) {
        HFONT f = CreateFontW(-size, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS,
                              CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Bahnschrift");
        SIZE sz;
        SelectObject(g_dc, f);
        GetTextExtentPoint32W(g_dc, name, (int)wcslen(name), &sz);
        if (sz.cx <= 172 || size == 18) return f;
        DeleteObject(f);
    }
    return NULL;
}

/* Short model names: "AMD Ryzen 9 9950X3D 16-Core Processor" -> "9950X3D" (the longest
   word with a digit, skipping "16-Core" and the like); "NVIDIA GeForce RTX 5090" -> "RTX 5090". */
static void LoadHardwareNames(void)
{
    char buf[128];
    DWORD len = sizeof buf, type;
    HKEY k;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0, KEY_READ, &k) == ERROR_SUCCESS) {
        if (RegQueryValueExA(k, "ProcessorNameString", NULL, &type, (BYTE *)buf, &len) == ERROR_SUCCESS && type == REG_SZ) {
            char *tok, *best = NULL, *ctx = NULL;
            buf[sizeof buf - 1] = 0;
            for (tok = strtok_s(buf, " ", &ctx); tok; tok = strtok_s(NULL, " ", &ctx)) {
                if (!strpbrk(tok, "0123456789") || strstr(tok, "Core") || strstr(tok, "GHz") || strchr(tok, '@')) continue;
                if (!best || strlen(tok) > strlen(best)) best = tok;
            }
            if (best) swprintf(g_cpuName, 40, L"%.20hs", best);
        }
        RegCloseKey(k);
    }
    if (g_gpu) {
        typedef int (*NvmlNameFn)(void *, char *, unsigned int);
        HMODULE m = GetModuleHandleA("nvml.dll");
        NvmlNameFn name = m ? (NvmlNameFn)(void (*)(void))GetProcAddress(m, "nvmlDeviceGetName") : NULL;
        char n[96];
        if (name && name(g_gpu, n, sizeof n) == 0) {
            const char *p = n;
            if (!_strnicmp(p, "NVIDIA ", 7)) p += 7;
            if (!_strnicmp(p, "GeForce ", 8)) p += 8;
            {
                /* "RTX 4070 Ti SUPER" -> "RTX 4070S Ti", "RTX 4080 SUPER" -> "RTX 4080S" */
                char t[96], *sup, *q;
                lstrcpynA(t, p, sizeof t);
                if ((sup = strstr(t, " SUPER")) != NULL) {
                    memmove(sup, sup + 6, strlen(sup + 6) + 1);
                    for (q = t; *q; q++)
                        if (*q >= '0' && *q <= '9' && (q == t || q[-1] == ' ')) {
                            while (*q >= '0' && *q <= '9') q++;
                            memmove(q + 1, q, strlen(q) + 1);
                            *q = 'S';
                            break;
                        }
                }
                swprintf(g_gpuName, 40, L"%.20hs", t);
            }
        }
    }
    g_fontCpuName = FitLabelFont(g_cpuName);
    g_fontGpuName = FitLabelFont(g_gpuName);
}

static int ReadGpuTemp(void)
{
    unsigned int t = 0;
    if (!g_gpu || g_nvmlTemp(g_gpu, 0 /* NVML_TEMPERATURE_GPU */, &t) != 0) return -1;
    return (int)t;
}

/* ======================================================================== */
/* Settings (izitemp.ini next to the exe)                                    */
/* ======================================================================== */
static wchar_t g_exe[MAX_PATH], g_dir[MAX_PATH], g_ini[MAX_PATH];
static int     g_black;               /* 1 = plain black background */
static int     g_tempEveryMs = 2000, g_wattEveryMs = 5000;   /* full-overlay limits */
static int     g_textMode;            /* 0 = auto (from the video's brightness), 1 = white, 2 = black */
static char    g_wantVideo[128];      /* file name on the cooler, "" = newest of yours */

static void LoadSettings(void)
{
    wchar_t buf[128];
    int i;
    g_black = GetPrivateProfileIntW(L"IziTemp", L"Black", 0, g_ini);
    g_brightness = GetPrivateProfileIntW(L"IziTemp", L"Brightness", 91, g_ini);
    if (g_brightness < 1 || g_brightness > 100) g_brightness = 91;
    g_screenOn = GetPrivateProfileIntW(L"IziTemp", L"ScreenOn", 1, g_ini) != 0;
    g_layout = GetPrivateProfileIntW(L"IziTemp", L"Layout", 2, g_ini) == 1 ? 1 : 2;
    g_showArcs = GetPrivateProfileIntW(L"IziTemp", L"Arcs", 0, g_ini) != 0;
    g_rotation = GetPrivateProfileIntW(L"IziTemp", L"Rotation", 0, g_ini) & 3;
    g_showNames = GetPrivateProfileIntW(L"IziTemp", L"ShowNames", 0, g_ini) != 0;
    g_showPump = GetPrivateProfileIntW(L"IziTemp", L"ShowPump", 0, g_ini) != 0;
    g_pumpFan = GetPrivateProfileIntW(L"IziTemp", L"PumpInput", 1, g_ini);
    if (g_pumpFan < 1 || g_pumpFan > 6) g_pumpFan = 1;
    g_textMode = GetPrivateProfileIntW(L"IziTemp", L"TextColor", 0, g_ini);
    if (g_textMode < 0 || g_textMode > 2) g_textMode = 0;
    /* The cooler seems to treat very dark overlay colours as see-through, so "black"
       text is a dark grey; its level can be tuned here (0-200). */
    g_textDarkLevel = GetPrivateProfileIntW(L"IziTemp", L"DarkText", 80, g_ini);
    if (g_textDarkLevel < 0 || g_textDarkLevel > 200) g_textDarkLevel = 80;
    /* Seconds between full overlays: TempEvery= for temperatures, WattEvery= for watts. */
    g_tempEveryMs = 1000 * GetPrivateProfileIntW(L"IziTemp", L"TempEvery", 2, g_ini);
    g_wattEveryMs = 1000 * GetPrivateProfileIntW(L"IziTemp", L"WattEvery", 5, g_ini);
    if (g_tempEveryMs < 1000) g_tempEveryMs = 1000;
    if (g_wattEveryMs < 1000) g_wattEveryMs = 1000;
    GetPrivateProfileStringW(L"IziTemp", L"Video", L"", buf, 128, g_ini);
    for (i = 0; buf[i] && i < 127; i++) g_wantVideo[i] = (char)(buf[i] < 128 ? buf[i] : '_');
    g_wantVideo[i] = 0;
}

static void SaveSettings(void)
{
    wchar_t buf[128];
    int i;
    for (i = 0; g_wantVideo[i] && i < 127; i++) buf[i] = (wchar_t)(unsigned char)g_wantVideo[i];
    buf[i] = 0;
    WritePrivateProfileStringW(L"IziTemp", L"Black", g_black ? L"1" : L"0", g_ini);
    WritePrivateProfileStringW(L"IziTemp", L"Video", buf, g_ini);
    swprintf(buf, 128, L"%d", g_brightness);
    WritePrivateProfileStringW(L"IziTemp", L"Brightness", buf, g_ini);
    WritePrivateProfileStringW(L"IziTemp", L"ScreenOn", g_screenOn ? L"1" : L"0", g_ini);
    WritePrivateProfileStringW(L"IziTemp", L"Layout", g_layout == 1 ? L"1" : L"2", g_ini);
    WritePrivateProfileStringW(L"IziTemp", L"Arcs", g_showArcs ? L"1" : L"0", g_ini);
    swprintf(buf, 128, L"%d", g_rotation);
    WritePrivateProfileStringW(L"IziTemp", L"Rotation", buf, g_ini);
    WritePrivateProfileStringW(L"IziTemp", L"ShowNames", g_showNames ? L"1" : L"0", g_ini);
    WritePrivateProfileStringW(L"IziTemp", L"ShowPump", g_showPump ? L"1" : L"0", g_ini);
    {
        wchar_t v[8];
        swprintf(v, 8, L"%d", g_pumpFan);
        WritePrivateProfileStringW(L"IziTemp", L"PumpInput", v, g_ini);
    }
    swprintf(buf, 128, L"%d", g_textMode);
    WritePrivateProfileStringW(L"IziTemp", L"TextColor", buf, g_ini);
    swprintf(buf, 128, L"%d", g_tempEveryMs / 1000);
    WritePrivateProfileStringW(L"IziTemp", L"TempEvery", buf, g_ini);
    swprintf(buf, 128, L"%d", g_wattEveryMs / 1000);
    WritePrivateProfileStringW(L"IziTemp", L"WattEvery", buf, g_ini);
}

/* Brightness (0-255) measured behind the text when a video was uploaded, -1 if unknown. */
static int VideoBrightness(const char *coolerPath)
{
    const char *n = strrchr(coolerPath, '/');
    wchar_t key[128];
    int i;
    n = n ? n + 1 : coolerPath;
    for (i = 0; n[i] && i < 127; i++) key[i] = (wchar_t)(unsigned char)n[i];
    key[i] = 0;
    return (int)GetPrivateProfileIntW(L"Brightness", key, -1, g_ini);
}

/* 1 when the current video was converted for the other orientation (upright vs 90). */
static int VideoNeedsReupload(void)
{
    const char *n;
    wchar_t key[128];
    int i;
    if (g_black || !g_video[0]) return 0;
    n = strrchr(g_video, '/');
    n = n ? n + 1 : g_video;
    for (i = 0; n[i] && i < 127; i++) key[i] = (wchar_t)(unsigned char)n[i];
    key[i] = 0;
    return (GetPrivateProfileIntW(L"Turned", key, 0, g_ini) != 0) != ((g_rotation & 1) != 0);
}

/* Last upload's measurement, kept in memory so the reconnect right after it doesn't
   depend on Windows having written the ini yet. */
static char g_lastName[80];
static int  g_lastBright = -1;

static int CurrentBrightness(void)
{
    const char *n = strrchr(g_video, '/');
    n = n ? n + 1 : g_video;
    if (g_lastName[0] && !strcmp(n, g_lastName)) return g_lastBright;
    return VideoBrightness(g_video);
}

static void UpdateTextColor(void)
{
    if (g_textMode == 1) g_textDark = 0;
    else if (g_textMode == 2) g_textDark = 1;
    else g_textDark = g_video[0] && CurrentBrightness() > 150;
}

/* ======================================================================== */
/* Shared state between the tray (main thread) and the cooler worker         */
/* ======================================================================== */
#define WM_TRAY    (WM_APP + 1)
#define WM_STATUS  (WM_APP + 2)
#define WM_BALLOON (WM_APP + 3)

static HWND             g_wnd;
static NOTIFYICONDATAW  g_nid;
static UINT             g_taskbarCreated;
static volatile LONG    g_quit, g_reconnect, g_uploadPending, g_brightPending;
static volatile LONG    g_ending, g_endDone;      /* Windows is restarting / shutting down */
static volatile LONG g_quitting;     /* Exit chosen in the tray menu */
static wchar_t          g_uploadFile[MAX_PATH];
static volatile int     g_curCpu = -1, g_curGpu = -1;
static wchar_t          g_balloonTitle[64], g_balloonText[256];

/* Progress shown in the tray tooltip (instant), not as notifications (Windows queues
   those, so several in a row arrive late). */
static wchar_t g_status[64];
static void SetStatus(const wchar_t *text)
{
    lstrcpynW(g_status, text ? text : L"", 64);
    PostMessageW(g_wnd, WM_STATUS, 0, 0);
}

static void Balloon(const wchar_t *title, const wchar_t *text)
{
    lstrcpynW(g_balloonTitle, title, 64);
    lstrcpynW(g_balloonText, text, 256);
    PostMessageW(g_wnd, WM_BALLOON, 0, 0);
}

/* Sleep in small steps so Exit and Upload react quickly. */
static void Nap(DWORD ms)
{
    while (ms && !g_quit && !g_uploadPending && !g_reconnect && !g_brightPending && !g_ending) {
        DWORD n = ms < 100 ? ms : 100;
        Sleep(n);
        ms -= n;
    }
}

/* ======================================================================== */
/* Connecting                                                                */
/* ======================================================================== */
static int g_playing, g_overlayFresh;

/* Why the last Connect failed: 1 = not found, 2 = can't open, 3 = no answer. */
static int   g_lastFail;
static DWORD g_openErr;

/* The cooler has a small always-on WCH chip (USB VID_1A86&PID_CA21, its own COM port).
   When the cooler is powered down it is gone from USB; the hello sent to that chip
   powers it up again, as the SPACE app does. */
static DWORD g_wokeAt;               /* when the power chip was last told to wake the cooler */

static int WakeCooler(void)
{
    HKEY usb, dev, inst, params;
    char devName[256], instName[256], com[32] = "", path[64];
    DWORD i, j, n, w;
    HANDLE h;
    DCB dcb;
    unsigned char hello[250];
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Enum\\USB", 0, KEY_READ, &usb) != ERROR_SUCCESS)
        return 0;
    for (i = 0; !com[0]; i++) {
        n = sizeof devName;
        if (RegEnumKeyExA(usb, i, devName, &n, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
        if (_strnicmp(devName, "VID_1A86&PID_CA21", 17) != 0) continue;
        if (RegOpenKeyExA(usb, devName, 0, KEY_READ, &dev) != ERROR_SUCCESS) continue;
        for (j = 0; !com[0]; j++) {
            n = sizeof instName;
            if (RegEnumKeyExA(dev, j, instName, &n, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
            if (RegOpenKeyExA(dev, instName, 0, KEY_READ, &inst) != ERROR_SUCCESS) continue;
            if (RegOpenKeyExA(inst, "Device Parameters", 0, KEY_READ, &params) == ERROR_SUCCESS) {
                DWORD type, len = sizeof com;
                if (RegQueryValueExA(params, "PortName", NULL, &type, (BYTE *)com, &len) != ERROR_SUCCESS ||
                    type != REG_SZ || _strnicmp(com, "COM", 3) != 0) com[0] = 0;
                RegCloseKey(params);
            }
            RegCloseKey(inst);
        }
        RegCloseKey(dev);
    }
    RegCloseKey(usb);
    if (!com[0]) { Log("Wake: no power chip found"); return 0; }
    snprintf(path, sizeof path, "\\\\.\\%s", com);
    h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) { Log("Wake: cannot open %s (error %lu)", com, GetLastError()); return 0; }
    memset(&dcb, 0, sizeof dcb);
    dcb.DCBlength = sizeof dcb;
    GetCommState(h, &dcb);
    dcb.BaudRate = 115200; dcb.ByteSize = 8; dcb.Parity = NOPARITY; dcb.StopBits = ONESTOPBIT;
    dcb.fBinary = TRUE; dcb.fDtrControl = DTR_CONTROL_ENABLE; dcb.fRtsControl = RTS_CONTROL_ENABLE;
    SetCommState(h, &dcb);
    memset(hello, 0, sizeof hello);
    hello[0] = 0x01; hello[1] = 0xEF; hello[2] = 0x69; hello[6] = 1; hello[10] = 0xC5; hello[11] = 0xD3;
    w = 0;
    WriteFile(h, hello, sizeof hello, &w, NULL);
    Sleep(200);
    CloseHandle(h);
    Log("Wake: hello sent to the power chip on %s", com);
    g_wokeAt = GetTickCount();
    return w == sizeof hello;
}

static int Connect(void)
{
    char com[32];
    int lastFail = g_lastFail;
    if (!FindPort(com, sizeof com)) { if (lastFail != 1) Log("Cooler not found in the registry"); g_lastFail = 1; return 0; }
    if (!OpenPort(com)) {
        static DWORD lastWake;
        g_openErr = GetLastError();
        if (lastFail != 2) Log("Cannot open %s (error %lu: cooler still starting, or another program has it)", com, g_openErr);
        /* Not on USB at all: powered down. Wake it, at most every 20 s (it takes a few
           seconds to start). */
        if (g_openErr == ERROR_FILE_NOT_FOUND && (!lastWake || GetTickCount() - lastWake > 20000)) {
            WakeCooler();
            lastWake = GetTickCount();
        }
        g_lastFail = 2; return 0;
    }
    /* After a power-on the port appears before the cooler's software is up: only go on
       once it answers the hello. */
    g_videoNext = !g_black;
    if (!Handshake()) { if (lastFail != 3) Log("Cooler on %s does not answer yet", com); g_lastFail = 3; return 0; }
    g_lastFail = 0;
    Log("Connected on %s", com);

    g_video[0] = 0;
    if (!g_black) {
        if (g_wantVideo[0]) snprintf(g_video, sizeof g_video, "/mnt/SDCARD/video/%s", g_wantVideo);
        else PickVideo();
    }
    if (g_video[0]) {
        /* Play straight away (the player was just stopped). Only if the cooler
           refuses, restart its player (82) - that takes ~3 s and flashes the
           screen, because the player lights it itself when it comes back. */
        char reply[1100];
        int tries, direct;
        DWORD t0 = GetTickCount();
        /* Starting a video lights the screen for a moment before its first frame,
           showing whatever is still in the cooler's picture memory. Put a black
           picture with the values there first (screen still dark), so that
           moment shows nothing old. */
        g_playing = 0;
        /* No picture before the video: the cooler starts fresh (it was powered down),
           and a picture here (with the numbers) is what flashed when the player lit up. */
        SendCmd(0x7B, 1, 0, -1);
        direct = StartVideo();
        if (direct) Log("Video started without a player restart");
        else {
            Log("Direct start refused: restarting the player");
            SendCmd(0x82, 1, -1, -1);
            Nap(300);
            for (tries = 0; tries < 80 && !g_quit; tries++) {
                PurgeComm(g_port, PURGE_RXCLEAR);
                SendCmd(0x01, 1, 0xC5, 0xD3);
                ReadReply(reply, sizeof reply);
                SendCmd(0x7B, 1, 0, -1);         /* the player lights the screen when it comes back */
                if (strstr(reply, "chs")) break;
                Nap(300);
            }
            Log("Player restart took %lu ms (%d checks)", GetTickCount() - t0, tries + 1);
        }
        if (g_video[0] && (direct || StartVideo())) {
            SendCmd(0x7B, 1, 0, -1);             /* starting the video may light it too */
            g_playing = 1;
            UpdateTextColor();
            Log("Text colour: %s (brightness %d, mode %d)", g_textDark ? "black" : "white",
                CurrentBrightness(), g_textMode);
            Render(ReadCpuTemp(), ReadGpuTemp());
            if (!SendOverlayFull()) { Log("Overlay failed"); return 0; }
            g_overlayFresh = 1;
            Sleep(300);                          /* the SPACE app waits ~0.3 s here */
            SendCmd(0x7B, 1, ScreenLevel(), -1); /* everything is in place: light up */
            Log("Showing video with temperatures (%lu ms after connecting)", GetTickCount() - t0);
            return 1;
        }
    }
    g_playing = 0;
    g_video[0] = 0;
    Render(ReadCpuTemp(), ReadGpuTemp());
    PrepFull();
    if (!SendFull()) { Log("Picture failed"); return 0; }
    SendCmd(0x7B, 1, ScreenLevel(), -1);     /* may still be dark from a video attempt */
    Log("Showing black background with temperatures");
    return 1;
}

static int RunHiddenLog(wchar_t *cmd, DWORD *code, const wchar_t *logFile)
{
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    HANDLE log = INVALID_HANDLE_VALUE;
    BOOL ok;
    memset(&si, 0, sizeof si); si.cb = sizeof si;
    if (logFile) {
        SECURITY_ATTRIBUTES sa;
        memset(&sa, 0, sizeof sa); sa.nLength = sizeof sa; sa.bInheritHandle = TRUE;
        log = CreateFileW(logFile, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, 0, NULL);
        if (log != INVALID_HANDLE_VALUE) {
            si.dwFlags = STARTF_USESTDHANDLES;
            si.hStdOutput = log; si.hStdError = log; si.hStdInput = NULL;
        }
    }
    ok = CreateProcessW(NULL, cmd, NULL, NULL, log != INVALID_HANDLE_VALUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    if (!ok) return 0;
    /* At most 3 minutes, so a stuck conversion can't hang IziTemp. */
    if (WaitForSingleObject(pi.hProcess, 180000) != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
        *code = 1;
    }
    else GetExitCodeProcess(pi.hProcess, code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return 1;
}

static int RunHidden(wchar_t *cmd, DWORD *code) { return RunHiddenLog(cmd, code, NULL); }

/* Animated WebP: RIFF....WEBP then a VP8X chunk whose flags have the animation bit. */
static int IsAnimatedWebp(const wchar_t *f)
{
    unsigned char h[21];
    DWORD got = 0;
    HANDLE fh = CreateFileW(f, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (fh == INVALID_HANDLE_VALUE) return 0;
    if (!ReadFile(fh, h, sizeof h, &got, NULL)) got = 0;
    CloseHandle(fh);
    return got == sizeof h && !memcmp(h, "RIFF", 4) && !memcmp(h + 8, "WEBPVP8X", 8) && (h[20] & 0x02);
}

/* ======================================================================== */
/* Upload: convert with Windows' own decoders (WIC, Media Foundation) and    */
/* its H.264 encoder, then send the MP4 to the cooler's card. No ffmpeg.     */
/* ======================================================================== */
/* GUIDs are spelled out here so the build doesn't depend on which of them a
   given MinGW's import libraries happen to carry. */
#define IZ_GUID(n, a, b, c, d0, d1, d2, d3, d4, d5, d6, d7) \
    static const GUID n = { a, b, c, { d0, d1, d2, d3, d4, d5, d6, d7 } }
IZ_GUID(IZ_CLSID_WICFactory, 0xcacaf262, 0x9370, 0x4615, 0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a);
IZ_GUID(IZ_IID_WICFactory,   0xec5ec8a9, 0xc395, 0x4314, 0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70);
IZ_GUID(IZ_WIC_BGRA,         0x6fddc324, 0x4e03, 0x4bfe, 0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0f);
IZ_GUID(IZ_MT_MAJOR,         0x48eba18e, 0xf8c9, 0x4687, 0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f);
IZ_GUID(IZ_MT_SUBTYPE,       0xf7e34c9a, 0x42e8, 0x4714, 0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5);
IZ_GUID(IZ_MT_FRAME_SIZE,    0x1652c33d, 0xd6b2, 0x4012, 0xb8, 0x34, 0x72, 0x03, 0x08, 0x49, 0xa3, 0x7d);
IZ_GUID(IZ_MT_FRAME_RATE,    0xc459a2e8, 0x3d2c, 0x4e44, 0xb1, 0x32, 0xfe, 0xe5, 0x15, 0x6c, 0x7b, 0xb0);
IZ_GUID(IZ_MT_PAR,           0xc6376a1e, 0x8d0a, 0x4027, 0xbe, 0x45, 0x6d, 0x9a, 0x0a, 0xd3, 0x9b, 0xb6);
IZ_GUID(IZ_MT_INTERLACE,     0xe2724bb8, 0xe676, 0x4806, 0xb4, 0xb2, 0xa8, 0xd6, 0xef, 0xb4, 0x4c, 0xcd);
IZ_GUID(IZ_MT_BITRATE,       0x20332624, 0xfb0d, 0x4d9e, 0xbd, 0x0d, 0xcb, 0xf6, 0x78, 0x6c, 0x10, 0x2e);
IZ_GUID(IZ_MT_STRIDE,        0x644b4e48, 0x1e02, 0x4516, 0xb0, 0xeb, 0xc0, 0x1c, 0xa9, 0xd4, 0x9a, 0xc6);
IZ_GUID(IZ_MT_PROFILE,       0xad76a80b, 0x2d5c, 0x4e0b, 0xb3, 0x75, 0x64, 0xe5, 0x20, 0x13, 0x70, 0x36);
IZ_GUID(IZ_MT_ALL_INDEP,     0xc9173739, 0x5e56, 0x461c, 0xb7, 0x13, 0x46, 0xfb, 0x99, 0x5c, 0xb9, 0x5f);
IZ_GUID(IZ_VIDEO,            0x73646976, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
IZ_GUID(IZ_H264,             0x34363248, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
IZ_GUID(IZ_RGB32,            0x00000016, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
IZ_GUID(IZ_SR_VIDEOPROC,     0xfb394f3d, 0xccf1, 0x42ee, 0xbb, 0xb3, 0xf9, 0xb8, 0x45, 0xd5, 0x68, 0x1d);
IZ_GUID(IZ_SR_ADVVIDEOPROC,  0x0f81da2c, 0xb537, 0x4672, 0xa8, 0xb2, 0xa6, 0x81, 0xb1, 0x73, 0x07, 0xa3);
IZ_GUID(IZ_IID_2DBUFFER,     0x7dc9d5f9, 0x9ed9, 0x44ec, 0x9b, 0xbf, 0x06, 0x00, 0xbb, 0x58, 0x9f, 0xbb);

#define FPS        24
#define FRAME_100NS (10000000LL / FPS)
#define STILL_S    5
#define MAX_S      60
#define BITRATE    2500000

static IWICImagingFactory *g_wic;

/* ---- the encoder: 480 x 480 BGRA frames in, H.264 MP4 out --------------- */
typedef struct {
    IMFSinkWriter *w;
    DWORD stream;
    LONGLONG n;                              /* frames written */
    unsigned char rot[W * H * 4];
    unsigned long long bsum, bcount;         /* brightness behind the text */
} Enc;

static int SetVideoType(IMFMediaType *t, const GUID *sub)
{
    HRESULT hr = IMFMediaType_SetGUID(t, &IZ_MT_MAJOR, &IZ_VIDEO);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &IZ_MT_SUBTYPE, sub);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT64(t, &IZ_MT_FRAME_SIZE, ((UINT64)W << 32) | H);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT64(t, &IZ_MT_FRAME_RATE, ((UINT64)FPS << 32) | 1);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT64(t, &IZ_MT_PAR, ((UINT64)1 << 32) | 1);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &IZ_MT_INTERLACE, 2 /* progressive */);
    return SUCCEEDED(hr);
}

static int EncOpen(Enc *e, const wchar_t *path)
{
    IMFMediaType *out = NULL, *in = NULL;
    HRESULT hr;
    int profile;
    memset(e, 0, sizeof *e);
    hr = MFCreateSinkWriterFromURL(path, NULL, NULL, &e->w);
    if (FAILED(hr)) { Log("Encoder: no sink writer (0x%08lX)", hr); return 0; }
    /* High profile like the SPACE app's x264 files; Main if this PC's encoder refuses it. */
    for (profile = 0; profile < 2; profile++) {
        if (out) { IMFMediaType_Release(out); out = NULL; }
        if (FAILED(MFCreateMediaType(&out)) || !SetVideoType(out, &IZ_H264)) break;
        IMFMediaType_SetUINT32(out, &IZ_MT_BITRATE, BITRATE);
        IMFMediaType_SetUINT32(out, &IZ_MT_PROFILE, profile == 0 ? 100 : 77);
        hr = IMFSinkWriter_AddStream(e->w, out, &e->stream);
        if (FAILED(hr)) { Log("Encoder: stream refused (0x%08lX)", hr); continue; }
        if (FAILED(MFCreateMediaType(&in)) || !SetVideoType(in, &IZ_RGB32)) break;
        IMFMediaType_SetUINT32(in, &IZ_MT_STRIDE, W * 4);            /* top-down rows */
        IMFMediaType_SetUINT32(in, &IZ_MT_ALL_INDEP, TRUE);
        hr = IMFSinkWriter_SetInputMediaType(e->w, e->stream, in, NULL);
        IMFMediaType_Release(in); in = NULL;
        if (SUCCEEDED(hr)) break;
        Log("Encoder: input refused for profile %d (0x%08lX)", profile == 0 ? 100 : 77, hr);
        /* a stream was added to this writer: start over with a fresh one */
        IMFSinkWriter_Release(e->w); e->w = NULL;
        if (FAILED(MFCreateSinkWriterFromURL(path, NULL, NULL, &e->w))) break;
    }
    if (out) IMFMediaType_Release(out);
    if (!e->w || FAILED(hr) || FAILED(hr = IMFSinkWriter_BeginWriting(e->w))) {
        Log("Encoder: could not start (0x%08lX)", hr);
        if (e->w) { IMFSinkWriter_Release(e->w); e->w = NULL; }
        return 0;
    }
    return 1;
}

/* One 480 x 480 top-down BGRA frame. Turned 90 degrees clockwise when the screen is. */
static int EncFrame(Enc *e, const unsigned char *px)
{
    IMFMediaBuffer *buf = NULL;
    IMFSample *s = NULL;
    BYTE *p;
    const unsigned char *src = px;
    HRESULT hr;
    int x, y;
    if (g_rotation & 1) {
        for (y = 0; y < H; y++)
            for (x = 0; x < W; x++)
                memcpy(e->rot + (y * W + x) * 4, px + ((W - 1 - x) * W + y) * 4, 4);
        src = e->rot;
    }
    for (y = 120; y < 390; y++)                 /* the text area, as luma 16-235 */
        for (x = 20; x < 460; x++) {
            const unsigned char *q = src + (y * W + x) * 4;
            e->bsum += 16 + ((66 * q[2] + 129 * q[1] + 25 * q[0] + 128) >> 8);
            e->bcount++;
        }
    hr = MFCreateMemoryBuffer(W * H * 4, &buf);
    if (SUCCEEDED(hr)) hr = IMFMediaBuffer_Lock(buf, &p, NULL, NULL);
    if (SUCCEEDED(hr)) {
        memcpy(p, src, W * H * 4);
        IMFMediaBuffer_Unlock(buf);
        hr = IMFMediaBuffer_SetCurrentLength(buf, W * H * 4);
    }
    if (SUCCEEDED(hr)) hr = MFCreateSample(&s);
    if (SUCCEEDED(hr)) hr = IMFSample_AddBuffer(s, buf);
    if (SUCCEEDED(hr)) hr = IMFSample_SetSampleTime(s, e->n * FRAME_100NS);
    if (SUCCEEDED(hr)) hr = IMFSample_SetSampleDuration(s, FRAME_100NS);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_WriteSample(e->w, e->stream, s);
    if (s) IMFSample_Release(s);
    if (buf) IMFMediaBuffer_Release(buf);
    if (FAILED(hr)) { Log("Encoder: frame %ld failed (0x%08lX)", (long)e->n, hr); return 0; }
    e->n++;
    return 1;
}

static int EncClose(Enc *e)
{
    HRESULT hr = E_FAIL;
    if (!e->w) return 0;
    if (e->n) hr = IMFSinkWriter_Finalize(e->w);
    IMFSinkWriter_Release(e->w); e->w = NULL;
    if (FAILED(hr)) Log("Encoder: finalize failed (0x%08lX)", hr);
    return SUCCEEDED(hr);
}

static int EncBrightness(const Enc *e) { return e->bcount ? (int)(e->bsum / e->bcount) : -1; }

/* ---- scaling: fill the round screen (scale up, keep the middle) ---------- */
/* src: top-down BGRA, opaque. dst: 480 x 480. */
static int FillScreen(const unsigned char *src, int w, int h, int stride, unsigned char *dst)
{
    IWICBitmap *bmp = NULL;
    IWICBitmapScaler *sc = NULL;
    WICRect r;
    double k = (double)W / w > (double)H / h ? (double)W / w : (double)H / h;
    UINT sw = (UINT)ceil(w * k - 1e-6), sh = (UINT)ceil(h * k - 1e-6);
    HRESULT hr;
    if (sw < W) sw = W;
    if (sh < H) sh = H;
    hr = IWICImagingFactory_CreateBitmapFromMemory(g_wic, w, h, &IZ_WIC_BGRA, stride, stride * h,
                                                   (BYTE *)src, &bmp);
    if (SUCCEEDED(hr)) hr = IWICImagingFactory_CreateBitmapScaler(g_wic, &sc);
    if (SUCCEEDED(hr)) hr = IWICBitmapScaler_Initialize(sc, (IWICBitmapSource *)bmp, sw, sh,
                                                        WICBitmapInterpolationModeFant);
    r.X = (sw - W) / 2; r.Y = (sh - H) / 2; r.Width = W; r.Height = H;
    if (SUCCEEDED(hr)) hr = IWICBitmapScaler_CopyPixels(sc, &r, W * 4, W * H * 4, dst);
    if (sc) IWICBitmapScaler_Release(sc);
    if (bmp) IWICBitmap_Release(bmp);
    return SUCCEEDED(hr);
}

/* Transparent parts show black, like on the screen. */
static void OnBlack(unsigned char *px, int n)
{
    int i;
    for (i = 0; i < n; i++, px += 4)
        if (px[3] != 255) {
            px[0] = (unsigned char)(px[0] * px[3] / 255);
            px[1] = (unsigned char)(px[1] * px[3] / 255);
            px[2] = (unsigned char)(px[2] * px[3] / 255);
            px[3] = 255;
        }
}

/* Any frame source as top-down BGRA. */
static unsigned char *ReadBGRA(IWICBitmapSource *src, UINT *w, UINT *h)
{
    IWICFormatConverter *cv = NULL;
    unsigned char *px = NULL;
    HRESULT hr = IWICBitmapSource_GetSize(src, w, h);
    if (SUCCEEDED(hr) && (*w == 0 || *h == 0 || *w > 16384 || *h > 16384)) hr = E_FAIL;
    if (SUCCEEDED(hr)) hr = IWICImagingFactory_CreateFormatConverter(g_wic, &cv);
    if (SUCCEEDED(hr)) hr = IWICFormatConverter_Initialize(cv, src, &IZ_WIC_BGRA, WICBitmapDitherTypeNone,
                                                           NULL, 0.0, WICBitmapPaletteTypeCustom);
    if (SUCCEEDED(hr) && !(px = (unsigned char *)malloc((size_t)*w * *h * 4))) hr = E_OUTOFMEMORY;
    if (SUCCEEDED(hr)) hr = IWICFormatConverter_CopyPixels(cv, NULL, *w * 4, *w * *h * 4, px);
    if (cv) IWICFormatConverter_Release(cv);
    if (FAILED(hr)) { free(px); px = NULL; }
    return px;
}

/* ---- pictures and GIFs --------------------------------------------------- */
static int MetaInt(IWICMetadataQueryReader *q, const wchar_t *name, int def)
{
    PROPVARIANT v;
    int r = def;
    if (!q) return def;
    PropVariantInit(&v);
    if (SUCCEEDED(IWICMetadataQueryReader_GetMetadataByName(q, name, &v))) {
        if (v.vt == VT_UI1) r = v.bVal;
        else if (v.vt == VT_UI2) r = v.uiVal;
        else if (v.vt == VT_UI4) r = (int)v.ulVal;
        else if (v.vt == VT_BOOL) r = v.boolVal ? 1 : 0;
    }
    PropVariantClear(&v);
    return r;
}

/* A GIF played on its own canvas: frames drawn in order, with each one's
   "what happens after me" rule (keep, clear, or restore what was there). */
typedef struct {
    IWICBitmapDecoder *dec;
    UINT count, next;
    int cw, ch;
    unsigned char *canvas, *saved;
    int lastL, lastT, lastW, lastH, lastDisp;
} Gif;

static void GifClear(Gif *g, int l, int t, int w, int h)
{
    int y;
    for (y = t; y < t + h && y < g->ch; y++)
        if (l < g->cw)
            memset(g->canvas + ((size_t)y * g->cw + l) * 4, 0, (size_t)((l + w > g->cw ? g->cw - l : w)) * 4);
}

static void GifRestart(Gif *g)
{
    memset(g->canvas, 0, (size_t)g->cw * g->ch * 4);
    g->next = 0; g->lastDisp = 0;
}

/* Draw the next frame; returns its time on screen in ms, 0 when it can't. */
static int GifStep(Gif *g)
{
    IWICBitmapFrameDecode *f = NULL;
    IWICMetadataQueryReader *q = NULL;
    unsigned char *px;
    UINT fw, fh, x, y;
    int l, t, delay, disp;
    if (g->lastDisp == 2) GifClear(g, g->lastL, g->lastT, g->lastW, g->lastH);
    else if (g->lastDisp == 3) memcpy(g->canvas, g->saved, (size_t)g->cw * g->ch * 4);
    if (FAILED(IWICBitmapDecoder_GetFrame(g->dec, g->next, &f))) return 0;
    IWICBitmapFrameDecode_GetMetadataQueryReader(f, &q);
    l = MetaInt(q, L"/imgdesc/Left", 0);
    t = MetaInt(q, L"/imgdesc/Top", 0);
    delay = MetaInt(q, L"/grctlext/Delay", 0);
    disp = MetaInt(q, L"/grctlext/Disposal", 0);
    if (q) IWICMetadataQueryReader_Release(q);
    if (disp == 3) memcpy(g->saved, g->canvas, (size_t)g->cw * g->ch * 4);
    px = ReadBGRA((IWICBitmapSource *)f, &fw, &fh);
    IWICBitmapFrameDecode_Release(f);
    if (!px) return 0;
    for (y = 0; y < fh; y++)
        for (x = 0; x < fw; x++) {
            int cx = l + (int)x, cy = t + (int)y;
            const unsigned char *s = px + ((size_t)y * fw + x) * 4;
            if (cx >= g->cw || cy >= g->ch || s[3] < 128) continue;   /* GIF: on or off */
            memcpy(g->canvas + ((size_t)cy * g->cw + cx) * 4, s, 4);
        }
    free(px);
    g->lastL = l; g->lastT = t; g->lastW = (int)fw; g->lastH = (int)fh; g->lastDisp = disp;
    g->next++;
    return (delay <= 1 ? 10 : delay) * 10;      /* 1/100 s; 0 or 1 plays as 0.1 s, like browsers */
}

/* Encode a picture (5 s) or an animated GIF (repeated to at least 5 s, at most 60 s). */
static int EncodePicture(Enc *e, const wchar_t *in)
{
    IWICBitmapDecoder *dec = NULL;
    IWICMetadataQueryReader *q = NULL;
    unsigned char *frame;
    Gif g;
    UINT count = 0;
    int ok = 0, n, total = 0, i;
    memset(&g, 0, sizeof g);
    if (FAILED(IWICImagingFactory_CreateDecoderFromFilename(g_wic, in, NULL, GENERIC_READ,
                                                            WICDecodeMetadataCacheOnDemand, &dec)))
        return -1;                                               /* not a picture: try it as a video */
    if (!(frame = (unsigned char *)malloc(W * H * 4))) { IWICBitmapDecoder_Release(dec); return 0; }
    IWICBitmapDecoder_GetFrameCount(dec, &count);
    if (count <= 1) {                                            /* a still picture */
        IWICBitmapFrameDecode *f = NULL;
        unsigned char *px;
        UINT w, h;
        if (SUCCEEDED(IWICBitmapDecoder_GetFrame(dec, 0, &f))) {
            px = ReadBGRA((IWICBitmapSource *)f, &w, &h);
            IWICBitmapFrameDecode_Release(f);
            if (px) {
                OnBlack(px, (int)(w * h));
                if (FillScreen(px, (int)w, (int)h, (int)w * 4, frame)) {
                    ok = 1;
                    for (n = 0; n < STILL_S * FPS && ok && !g_quit; n++) ok = EncFrame(e, frame);
                }
                free(px);
            }
        }
        IWICBitmapDecoder_Release(dec);
        free(frame);
        Log("Picture: %s", ok ? "encoded" : "failed");
        return ok;
    }
    /* Animated (GIF): canvas size from the file's screen descriptor. */
    g.dec = dec; g.count = count;
    IWICBitmapDecoder_GetMetadataQueryReader(dec, &q);
    g.cw = MetaInt(q, L"/logscrdesc/Width", 0);
    g.ch = MetaInt(q, L"/logscrdesc/Height", 0);
    if (q) IWICMetadataQueryReader_Release(q);
    if (g.cw <= 0 || g.ch <= 0) {
        IWICBitmapFrameDecode *f = NULL;
        UINT w = 0, h = 0;
        if (SUCCEEDED(IWICBitmapDecoder_GetFrame(dec, 0, &f))) {
            IWICBitmapFrameDecode_GetSize(f, &w, &h);
            IWICBitmapFrameDecode_Release(f);
        }
        g.cw = (int)w; g.ch = (int)h;
    }
    if (g.cw <= 0 || g.ch <= 0 || g.cw > 8192 || g.ch > 8192) { IWICBitmapDecoder_Release(dec); free(frame); return 0; }
    g.canvas = (unsigned char *)malloc((size_t)g.cw * g.ch * 4);
    g.saved = (unsigned char *)malloc((size_t)g.cw * g.ch * 4);
    if (!g.canvas || !g.saved) goto done;

    /* Length of one pass, then how many passes make at least 5 s. */
    {
        IWICBitmapFrameDecode *f;
        for (i = 0; i < (int)count; i++) {
            int d = 0;
            f = NULL;
            if (SUCCEEDED(IWICBitmapDecoder_GetFrame(dec, i, &f))) {
                IWICMetadataQueryReader *fq = NULL;
                IWICBitmapFrameDecode_GetMetadataQueryReader(f, &fq);
                d = MetaInt(fq, L"/grctlext/Delay", 0);
                if (fq) IWICMetadataQueryReader_Release(fq);
                IWICBitmapFrameDecode_Release(f);
            }
            total += (d <= 1 ? 10 : d) * 10;
        }
    }
    Log("GIF: %u frames, %d ms, %dx%d", count, total, g.cw, g.ch);
    {
        int passes = total >= STILL_S * 1000 ? 1 : (STILL_S * 1000 + total - 1) / total;
        long long length = (long long)total * passes, shownUntil = 0, clock = 0;
        int frames;
        unsigned char *flat = (unsigned char *)malloc((size_t)g.cw * g.ch * 4);
        if (!flat) goto done;
        if (length > MAX_S * 1000) length = MAX_S * 1000;
        frames = (int)(length * FPS / 1000);
        GifRestart(&g);
        ok = 1;
        for (n = 0; n < frames && ok && !g_quit; n++) {
            long long tms = (long long)n * 1000 / FPS;
            int changed = 0;
            while (shownUntil <= tms) {                         /* bring the GIF up to time tms */
                int d;
                if (g.next >= g.count) GifRestart(&g);
                d = GifStep(&g);
                if (!d) { ok = 0; break; }
                clock += d; shownUntil = clock; changed = 1;
            }
            if (!ok) break;
            if (changed) {
                memcpy(flat, g.canvas, (size_t)g.cw * g.ch * 4);
                OnBlack(flat, g.cw * g.ch);
                if (!FillScreen(flat, g.cw, g.ch, g.cw * 4, frame)) { ok = 0; break; }
            }
            ok = EncFrame(e, frame);
        }
        free(flat);
    }
done:
    free(g.canvas); free(g.saved); free(frame);
    IWICBitmapDecoder_Release(dec);
    Log("GIF: %s", ok ? "encoded" : "failed");
    return ok;
}

/* ---- videos (anything Windows can play: MP4, MOV, WMV, AVI, ...) ---------- */
static int EncodeVideo(Enc *e, const wchar_t *in)
{
    IMFAttributes *attr = NULL;
    IMFSourceReader *rd = NULL;
    IMFMediaType *t = NULL;
    unsigned char *cur = NULL, *tmp = NULL;
    LONGLONG first = -1, lastEnd = 0, maxT = (LONGLONG)MAX_S * 10000000;
    UINT32 vw = 0, vh = 0;
    LONG stride = 0;
    int ok = 1, have = 0, got = 0;
    HRESULT hr;

    /* Windows 8+: "advanced" processing turns any format into RGB32. The two
       processing options can't be set together, so try one, then the other. */
    {
        int k;
        hr = E_FAIL;
        for (k = 0; k < 3 && FAILED(hr); k++) {
            attr = NULL;
            if (k < 2 && SUCCEEDED(MFCreateAttributes(&attr, 1)))
                IMFAttributes_SetUINT32(attr, k == 0 ? &IZ_SR_ADVVIDEOPROC : &IZ_SR_VIDEOPROC, TRUE);
            hr = MFCreateSourceReaderFromURL(in, attr, &rd);
            if (attr) IMFAttributes_Release(attr);
            if (FAILED(hr)) Log("Video: open try %d failed (0x%08lX)", k + 1, hr);
        }
    }
    if (FAILED(hr)) { Log("Video: can't open (0x%08lX)", hr); return 0; }
    IMFSourceReader_SetStreamSelection(rd, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    IMFSourceReader_SetStreamSelection(rd, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    hr = MFCreateMediaType(&t);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &IZ_MT_MAJOR, &IZ_VIDEO);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &IZ_MT_SUBTYPE, &IZ_RGB32);
    if (SUCCEEDED(hr)) hr = IMFSourceReader_SetCurrentMediaType(rd, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, t);
    if (t) { IMFMediaType_Release(t); t = NULL; }
    if (SUCCEEDED(hr)) hr = IMFSourceReader_GetCurrentMediaType(rd, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &t);
    if (SUCCEEDED(hr)) {
        UINT64 fs = 0;
        UINT32 st = 0;
        IMFMediaType_GetUINT64(t, &IZ_MT_FRAME_SIZE, &fs);
        vw = (UINT32)(fs >> 32); vh = (UINT32)fs;
        if (SUCCEEDED(IMFMediaType_GetUINT32(t, &IZ_MT_STRIDE, &st))) stride = (LONG)st;
        else stride = (LONG)vw * 4;
        IMFMediaType_Release(t);
    }
    if (FAILED(hr) || !vw || !vh || vw > 8192 || vh > 8192) {
        Log("Video: no usable picture stream (0x%08lX, %ux%u)", hr, vw, vh);
        IMFSourceReader_Release(rd);
        return 0;
    }
    Log("Video: %ux%u, stride %ld", vw, vh, (long)stride);
    cur = (unsigned char *)malloc(W * H * 4);
    tmp = (unsigned char *)malloc((size_t)vw * vh * 4);
    if (!cur || !tmp) ok = 0;

    while (ok && !g_quit) {
        DWORD flags = 0;
        LONGLONG ts = 0, dur = 0;
        IMFSample *s = NULL;
        hr = IMFSourceReader_ReadSample(rd, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, NULL, &flags, &ts, &s);
        if (FAILED(hr)) { Log("Video: read failed (0x%08lX)", hr); if (!got) ok = 0; break; }
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {   /* size changed mid-stream */
            UINT64 fs = 0;
            UINT32 st = 0;
            if (SUCCEEDED(IMFSourceReader_GetCurrentMediaType(rd, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &t))) {
                IMFMediaType_GetUINT64(t, &IZ_MT_FRAME_SIZE, &fs);
                stride = SUCCEEDED(IMFMediaType_GetUINT32(t, &IZ_MT_STRIDE, &st)) ? (LONG)st
                                                                                  : (LONG)(UINT32)(fs >> 32) * 4;
                IMFMediaType_Release(t); t = NULL;
                if ((UINT32)(fs >> 32) && (UINT32)fs &&
                    ((UINT32)(fs >> 32) != vw || (UINT32)fs != vh)) {
                    vw = (UINT32)(fs >> 32); vh = (UINT32)fs;
                    if (vw > 8192 || vh > 8192) { if (s) IMFSample_Release(s); ok = 0; break; }
                    free(tmp);
                    if (!(tmp = (unsigned char *)malloc((size_t)vw * vh * 4))) { if (s) IMFSample_Release(s); ok = 0; break; }
                }
            }
        }
        if (!s) { if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break; continue; }
        IMFSample_GetSampleDuration(s, &dur);
        if (dur <= 0) dur = FRAME_100NS;
        if (first < 0) first = ts;
        ts -= first;
        if (ts >= maxT) { IMFSample_Release(s); break; }

        /* Frames before this one get the previous picture. */
        while (have && e->n * FRAME_100NS < ts && ok) ok = EncFrame(e, cur);

        {   /* copy the decoded picture out, rows top-down */
            IMFMediaBuffer *b = NULL;
            IMF2DBuffer *b2 = NULL;
            BYTE *p = NULL;
            LONG pitch = 0;
            DWORD len = 0;
            UINT32 y;
            int copied = 0;
            if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(s, &b))) {
                if (SUCCEEDED(IMFMediaBuffer_QueryInterface(b, &IZ_IID_2DBUFFER, (void **)&b2))) {
                    if (SUCCEEDED(IMF2DBuffer_Lock2D(b2, &p, &pitch))) {
                        for (y = 0; y < vh; y++) memcpy(tmp + (size_t)y * vw * 4, p + (LONGLONG)y * pitch, vw * 4);
                        IMF2DBuffer_Unlock2D(b2);
                        copied = 1;
                    }
                    IMF2DBuffer_Release(b2);
                }
                if (!copied && SUCCEEDED(IMFMediaBuffer_Lock(b, &p, NULL, &len))) {
                    LONG a = stride < 0 ? -stride : stride;
                    if (a >= (LONG)vw * 4 && len >= (DWORD)a * vh) {
                        for (y = 0; y < vh; y++) {
                            BYTE *row = stride < 0 ? p + (size_t)(vh - 1 - y) * a : p + (size_t)y * a;
                            memcpy(tmp + (size_t)y * vw * 4, row, vw * 4);
                        }
                        copied = 1;
                    }
                    IMFMediaBuffer_Unlock(b);
                }
                IMFMediaBuffer_Release(b);
            }
            IMFSample_Release(s);
            if (!copied) { Log("Video: can't read a frame"); continue; }
        }
        {   /* RGB32 leaves the 4th byte undefined: make it opaque */
            size_t i, n = (size_t)vw * vh;
            for (i = 0; i < n; i++) tmp[i * 4 + 3] = 255;
        }
        if (!FillScreen(tmp, (int)vw, (int)vh, (int)vw * 4, cur)) { ok = 0; break; }
        have = 1; got++;
        lastEnd = ts + dur;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    }
    /* Hold the last picture for its own duration (at least one frame). */
    if (ok && have) {
        if (lastEnd > maxT) lastEnd = maxT;
        do ok = EncFrame(e, cur); while (ok && e->n * FRAME_100NS < lastEnd);
    }
    Log("Video: %d pictures in, %ld frames out", got, (long)e->n);
    free(cur); free(tmp);
    IMFSourceReader_Release(rd);
    return ok && have;
}

static int Convert(const wchar_t *in, const wchar_t *out, int *bright)
{
    Enc *e = (Enc *)malloc(sizeof(Enc));
    int r, ok;
    *bright = -1;
    if (!e) return 0;
    if (!g_wic && FAILED(CoCreateInstance(&IZ_CLSID_WICFactory, NULL, CLSCTX_INPROC_SERVER,
                                          &IZ_IID_WICFactory, (void **)&g_wic))) {
        Log("No WIC"); free(e); return 0;
    }
    if (!EncOpen(e, out)) { free(e); return 0; }
    r = EncodePicture(e, in);
    if (r < 0) r = EncodeVideo(e, in);
    ok = EncClose(e) && r > 0;
    if (ok) *bright = EncBrightness(e);
    free(e);
    if (!ok) DeleteFileW(out);
    return ok;
}

/* Cooler file name: ASCII letters, digits, - and _, plus a time stamp, .mp4 */
static void CoolerName(const wchar_t *in, char *name, int size)
{
    const wchar_t *base = wcsrchr(in, L'\\'), *s;
    SYSTEMTIME t;
    int o = 0;
    base = base ? base + 1 : in;
    for (s = base; *s && *s != L'.' && o < 40; s++)
        name[o++] = ((*s >= L'a' && *s <= L'z') || (*s >= L'A' && *s <= L'Z') ||
                     (*s >= L'0' && *s <= L'9') || *s == L'-' || *s == L'_') ? (char)*s : '_';
    GetLocalTime(&t);
    snprintf(name + o, size - o, "_%02d%02d%02d.mp4", t.wHour, t.wMinute, t.wSecond);
}

/* Wait up to ms for an answer from the cooler. */
static int WaitReply(char *reply, int size, DWORD ms)
{
    DWORD t0 = GetTickCount();
    do {
        if (ReadReply(reply, size) > 0) {
            int k;
            for (k = 0; k < size - 1 && reply[k]; k++) ;
            if (k) return 1;
        }
    } while (GetTickCount() - t0 < ms);
    return 0;
}

static void DoUpload(void)
{
    wchar_t file[MAX_PATH], tmp[MAX_PATH], mp4[MAX_PATH], msg[300];
    char name[80], path[200], reply[2048], com[32];
    unsigned char *data = NULL, *blocks = NULL, hdr[250];
    DWORD size = 0, nblocks, i, len;
    HANDLE f;
    int bright = -1;

    lstrcpynW(file, g_uploadFile, MAX_PATH);
    SetStatus(L"Converting...");
    (void)tmp;
    swprintf(mp4, MAX_PATH, L"%ls\\upload.mp4", g_dir);
    DeleteFileW(mp4);
    if (IsAnimatedWebp(file)) {
        Balloon(L"IziTemp", L"Animated WebP is not supported by Windows. Use the GIF or MP4 version of it.");
        return;
    }
    MFStartup(MF_VERSION, MFSTARTUP_FULL);
    {
        int okc = Convert(file, mp4, &bright);
        MFShutdown();
        if (!okc) {
            Balloon(L"IziTemp", L"Could not convert this file. Windows can't read it, or it has no picture.");
            return;
        }
    }

    {
        DWORD err = 0;
        int tries;
        f = INVALID_HANDLE_VALUE;
        for (tries = 0; tries < 10 && f == INVALID_HANDLE_VALUE; tries++) {   /* antivirus may hold it a moment */
            f = CreateFileW(mp4, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, 0, NULL);
            if (f == INVALID_HANDLE_VALUE) { err = GetLastError(); Sleep(300); }
        }
        if (f != INVALID_HANDLE_VALUE) {
            size = GetFileSize(f, NULL);
            if (size == INVALID_FILE_SIZE) { err = GetLastError(); size = 0; }
            data = (unsigned char *)malloc(size ? size : 1);
            if (data && size && (!ReadFile(f, data, size, &len, NULL) || len != size)) { err = GetLastError(); size = 0; }
            CloseHandle(f);
        }
        if (!data || !size) {
            swprintf(msg, 300, L"Could not read the converted video (error %lu, size %lu). See izitemp.log in the IziTemp folder.",
                     err, size);
            Balloon(L"IziTemp", msg);
            free(data); return;
        }
    }
    {
        Log("Brightness behind the text: %d", bright);
        DeleteFileW(mp4);
        CoolerName(file, name, sizeof name);
        if (bright >= 0) {
            wchar_t key[128], val[16];
            int k;
            for (k = 0; name[k] && k < 127; k++) key[k] = (wchar_t)(unsigned char)name[k];
            key[k] = 0;
            swprintf(val, 16, L"%d", bright);
            WritePrivateProfileStringW(L"Brightness", key, val, g_ini);
        }
        lstrcpynA(g_lastName, name, sizeof g_lastName);
        g_lastBright = bright;
        {
            wchar_t key[128];
            int k;
            for (k = 0; name[k] && k < 127; k++) key[k] = (wchar_t)(unsigned char)name[k];
            key[k] = 0;
            WritePrivateProfileStringW(L"Turned", key, (g_rotation & 1) ? L"1" : L"0", g_ini);
            WritePrivateProfileStringW(NULL, NULL, NULL, g_ini);          /* flush to disk now */
        }
    }
    snprintf(path, sizeof path, "/mnt/SDCARD/video/%s", name);

    ClosePort();
    if (!FindPort(com, sizeof com) || !OpenPort(com)) {
        Balloon(L"IziTemp", L"Cooler not found. Is SPACE LCD Software still running?");
        free(data); return;
    }
    SetStatus(L"Uploading 0%");

    /* As recorded from the SPACE app: hello, stop the player, create, data, check. */
    SendCmd(0x01, 1, 0xC5, 0xD3);  WaitReply(reply, sizeof reply, 2000);
    SendCmd(0x79, 1, -1, -1);      Sleep(200);
    SendCmd(0x96, 1, -1, -1);      WaitReply(reply, sizeof reply, 2000);
    DeleteOldVideos(g_wantVideo[0] ? g_wantVideo : NULL);    /* room on the card */

    len = (DWORD)strlen(path);
    memset(hdr, 0, sizeof hdr);
    hdr[0] = 0x6F; hdr[1] = 0xEF; hdr[2] = 0x69;
    hdr[3] = (unsigned char)(len >> 24); hdr[4] = (unsigned char)(len >> 16);
    hdr[5] = (unsigned char)(len >> 8);  hdr[6] = (unsigned char)len;
    memcpy(hdr + 10, path, len);
    hdr[10 + len] = (unsigned char)size;         hdr[11 + len] = (unsigned char)(size >> 8);
    hdr[12 + len] = (unsigned char)(size >> 16); hdr[13 + len] = (unsigned char)(size >> 24);
    PurgeComm(g_port, PURGE_RXCLEAR);
    WriteAll(hdr, sizeof hdr);
    if (!WaitReply(reply, sizeof reply, 5000) || !strstr(reply, "create_success")) {
        Log("Upload: the cooler did not accept the file (%s)", reply[0] ? reply : "no answer");
        Balloon(L"IziTemp", L"The cooler did not accept the file.");
        free(data); ClosePort(); return;
    }

    nblocks = (size + 248) / 249;                /* 249 data bytes + 0x00 per block */
    blocks = (unsigned char *)calloc(nblocks, 250);
    if (!blocks) { free(data); ClosePort(); return; }
    for (i = 0; i < nblocks; i++) {
        DWORD n = size - i * 249 < 249 ? size - i * 249 : 249;
        memcpy(blocks + i * 250, data + i * 249, n);
    }
    {
        int lastPct = -1;
        for (i = 0; i < nblocks * 250 && !g_quit; ) {
            DWORD n = nblocks * 250 - i < 65500 ? nblocks * 250 - i : 65500;
            int pct;
            if (!WriteAll(blocks + i, n)) break;
            i += n;
            pct = (int)((unsigned long long)i * 100 / (nblocks * 250));
            if (pct / 5 != lastPct / 5) {
                wchar_t st[32];
                swprintf(st, 32, L"Uploading %d%%", pct);
                SetStatus(st);
                lastPct = pct;
            }
        }
    }
    free(blocks); free(data);
    WaitReply(reply, sizeof reply, 5000);         /* file_rev_done */

    SendPathCmd(0x6E, 0, path);
    WaitReply(reply, sizeof reply, 3000);
    if ((DWORD)atol(reply) != size) {
        Log("Upload: size check failed (%s on the cooler, %lu sent)", reply[0] ? reply : "no answer", size);
        Balloon(L"IziTemp", L"Upload failed (size check). Try again.");
        ClosePort(); return;
    }
    DeleteOldVideos(name);                        /* only the new one stays */

    lstrcpynA(g_wantVideo, name, sizeof g_wantVideo);
    g_black = 0;
    SaveSettings();
    swprintf(msg, 300, L"Uploaded %hs. Starting it now.", name);
    Balloon(L"IziTemp", msg);
    ClosePort();                                   /* reconnect plays the new video */
}

/* ======================================================================== */
/* Self-repair: the cooler's USB link can jam (Windows then calls the port   */
/* "not functioning", or it stays silent). Restarting the USB device in      */
/* Windows clears it, like: pnputil /restart-device "USB\VID_1D6B&PID_0121..." */
/* ======================================================================== */
static void RestartCooler(void)
{
    HKEY usb, dev;
    char devName[256], instName[256];
    char ids[8][560];
    int nids = 0, pass, k;
    DWORD i, j, n;
    wchar_t sys[MAX_PATH];
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Enum\\USB", 0, KEY_READ, &usb) != ERROR_SUCCESS)
        return;
    /* The interface (…&MI_00) first, then the device itself, as tested by hand. */
    for (pass = 0; pass < 2; pass++)
        for (i = 0; nids < 8; i++) {
            n = sizeof devName;
            if (RegEnumKeyExA(usb, i, devName, &n, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
            if (_strnicmp(devName, "VID_1D6B&PID_0121", 17) != 0) continue;
            if ((strstr(devName, "&MI_") != NULL) != (pass == 0)) continue;
            if (RegOpenKeyExA(usb, devName, 0, KEY_READ, &dev) != ERROR_SUCCESS) continue;
            for (j = 0; nids < 8; j++) {
                n = sizeof instName;
                if (RegEnumKeyExA(dev, j, instName, &n, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
                snprintf(ids[nids++], sizeof ids[0], "USB\\%s\\%s", devName, instName);
            }
            RegCloseKey(dev);
        }
    RegCloseKey(usb);
    GetSystemDirectoryW(sys, MAX_PATH);
    for (k = 0; k < nids && !g_quit; k++) {
        wchar_t cmd[1024];
        DWORD code = 1;
        swprintf(cmd, 1024, L"\"%ls\\pnputil.exe\" /restart-device \"%hs\"", sys, ids[k]);
        if (!RunHidden(cmd, &code)) code = (DWORD)-1;
        Log("Restart USB device %s: %s (%ld)", ids[k], code == 0 ? "done" : "failed", (long)code);
    }
}

/* ======================================================================== */
/* The cooler worker thread                                                  */
/* ======================================================================== */
static DWORD WINAPI Worker(LPVOID unused)
{
    char reply[1100];
    int haveCpu, haveGpu;
    DWORD lastSensorTry;
    (void)unused;

    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (!InitDraw()) return 0;
    haveCpu = InitCpuSensor();
    haveGpu = InitGpuSensor();
    if (g_showPump && InitFanSensor()) LogAllFans();
    LoadHardwareNames();
    Log("Hardware: %ls / %ls", g_cpuName, g_gpuName);
    Log("CPU sensor %s, GPU sensor %s, CPU power %s", haveCpu ? "OK" : "not ready",
        haveGpu ? "OK" : "not ready", InitCpuPower() ? "OK" : "not available");
    lastSensorTry = GetTickCount();

    while (!g_quit) {
        DWORD t0 = GetTickCount();
        int cpu, gpu;

        /* Windows is going down: dark screen, then send nothing more. At the next login
           IziTemp starts again and its hello sets the brightness back. */
        if (g_ending) {
            if (!g_endDone) {
                if (g_port != INVALID_HANDLE_VALUE) {
                    /* Dark, then power the cooler down like the SPACE app ("Shutdown pwr",
                       0x83): next time it starts fresh, without its old frame. IziTemp
                       wakes it again through its power chip. */
                    SendCmd(0x7B, 1, 0, -1);  Sleep(60);
                    SendCmd(0x83, 1, -1, -1); Sleep(100);
                    SendCmd(0x79, 1, -1, -1);
                    g_playing = 0;
                }
                Log(g_quitting ? "Exit: screen off" : "Windows is ending the session: screen off");
                InterlockedExchange(&g_endDone, 1);
            }
            Sleep(200);
            continue;
        }

        if (g_uploadPending) {
            DoUpload();
            SetStatus(NULL);
            InterlockedExchange(&g_uploadPending, 0);
            continue;
        }
        if (g_reconnect) { InterlockedExchange(&g_reconnect, 0); ClosePort(); }
        if (g_port == INVALID_HANDLE_VALUE) {
            /* Found but jammed: Windows says "not functioning" (error 31), the hello
               can't even be sent, or it stays silent for 15 s. Then restart its USB
               device, at most every 2 minutes. */
            static DWORD failSince, lastRepair;
            if (!Connect()) {
                DWORD now = GetTickCount();
                ClosePort();
                if (g_lastFail == 1 || (g_lastFail == 2 && g_openErr == ERROR_FILE_NOT_FOUND)) failSince = 0;
                else {
                    if (!failSince) failSince = now;
                    if ((now - failSince > 15000 || (g_lastFail == 2 && g_openErr == ERROR_GEN_FAILURE) ||
                         (g_lastFail == 3 && g_helloStuck)) &&
                        (!lastRepair || now - lastRepair > 120000)) {
                        Log("Cooler stuck (%s), restarting its USB device",
                            g_lastFail == 2 ? "port not working" : g_helloStuck ? "hello not sent" : "no answer");
                        RestartCooler();
                        lastRepair = GetTickCount(); failSince = 0;
                        Nap(3000);
                        continue;
                    }
                }
                /* Just woken: it boots in a few seconds, so check often to connect
                   the moment it's up. Otherwise every 3 s. */
                Nap(g_wokeAt && GetTickCount() - g_wokeAt < 30000 ? 250 : 3000);
                continue;
            }
            failSince = 0;
        }
        if (g_brightPending) {
            InterlockedExchange(&g_brightPending, 0);
            SendCmd(0x7B, 1, ScreenLevel(), -1);
            Log("Brightness %d", ScreenLevel());
        }

        /* Sensors may not be ready right after login: retry every 30 s. */
        if ((!haveCpu || !haveGpu) && GetTickCount() - lastSensorTry > 30000) {
            if (!haveCpu) haveCpu = InitCpuSensor();
            if (!haveGpu) haveGpu = InitGpuSensor();
            lastSensorTry = GetTickCount();
        }
        cpu = ReadCpuTemp();
        gpu = ReadGpuTemp();
        g_cpuW = ReadCpuPower();
        g_gpuW = ReadGpuPower();
        if (g_showPump && g_pioState == 1) {
            int r = ReadFanRpm(0, g_pumpFan - 1);
            InterlockedExchange(&g_pumpRpm, r >= 0 ? (r + 5) / 10 * 10 : -1);   /* steps of 10 */
        }
        Render(cpu, gpu);
        if (Poll(reply, sizeof reply) < 0) { Log("Write failed, reconnecting"); ClosePort(); continue; }
        /* A cooler that stops answering (power loss, reboot) gets a fresh connection. */
        {
            static int silent;
            if (!reply[0]) {
                if (++silent >= 5) { Log("No answer for 5 s, reconnecting"); silent = 0; ClosePort(); continue; }
            }
            else silent = 0;
        }

        if (g_playing) {
            /* A changed reading gets the whole overlay again (picture + mask), like at
               startup, which always comes out complete. Small updates leave holes in
               digits that change shape. */
            static int shownCpu = -1000, shownGpu = -1000, shownCW = -1000, shownGW = -1000, shownLayout = -1;
            static int shownPump = -1000;
            int cw = (g_layout == 2) ? g_cpuW : 0, gw = (g_layout == 2) ? g_gpuW : 0;
            int pr = g_showPump ? (int)g_pumpRpm : -1;
            if (g_overlayFresh) {                     /* Connect just sent this frame */
                shownCpu = cpu; shownGpu = gpu; shownCW = cw; shownGW = gw; shownLayout = g_layout;
                shownPump = pr;
                g_overlayFresh = 0;
            }
            /* Limits, to keep the cooler's work (and any writes to its card) low:
               a changed temperature or layout at most every 2 s, watts alone every 5 s. */
            static DWORD lastFull;
            DWORD since = GetTickCount() - lastFull;
            int tempChanged = cpu != shownCpu || gpu != shownGpu || g_layout != shownLayout;
            int wattChanged = cw != shownCW || gw != shownGW || pr != shownPump;
            if (strstr(reply, "needReSend") &&
                ((tempChanged && since >= (DWORD)g_tempEveryMs) || (wattChanged && since >= (DWORD)g_wattEveryMs))) {
                lastFull = GetTickCount();
                if (!SendOverlayFull()) { ClosePort(); continue; }
                Log("Full overlay: CPU %d GPU %d, %d W / %d W, pump %d", cpu, gpu, cw, gw, pr);
                shownCpu = cpu; shownGpu = gpu; shownCW = cw; shownGW = gw; shownLayout = g_layout;
                shownPump = pr;
                Nap(300);
            }
            else if (!strstr(reply, "needReSend")) { /* still busy with the overlay: wait */ }
            else if ((tempChanged || wattChanged) && !strstr(reply, "needReSend:1")) {
                /* Changed, but too soon for another full overlay: keep showing the last
                   complete one (a small update would leave holes in the digits). */
                memcpy(g_fb, g_sent, sizeof g_sent);
                memcpy(g_mask, g_sentMask, sizeof g_sentMask);
                if (!SendOverlayChanges()) { ClosePort(); continue; }
            }
            else if (strstr(reply, "needReSend:1")) {
                Log("Cooler asked for the overlay again");
                if (!SendOverlayFull()) { ClosePort(); continue; }
            }
            else if (!SendOverlayChanges()) { ClosePort(); continue; }
        }
        else if (strstr(reply, "needReSend:1")) {
            Log("Cooler asked for the picture again");
            if (!SendFull()) { ClosePort(); continue; }
        }
        else if (!SendChanges()) { ClosePort(); continue; }

        if (cpu != g_curCpu || gpu != g_curGpu) {
            g_curCpu = cpu; g_curGpu = gpu;
            PostMessageW(g_wnd, WM_STATUS, 0, 0);
        }
        {
            DWORD el = GetTickCount() - t0;
            if (el < 1000) Nap(1000 - el);
        }
    }
    ClosePort();
    return 0;
}

/* ======================================================================== */
/* Start at login: a scheduled task with highest privileges (no UAC prompt)  */
/* ======================================================================== */
static int TaskExists(void)
{
    wchar_t cmd[256];
    DWORD code = 1;
    lstrcpyW(cmd, L"schtasks.exe /Query /TN IziTemp");
    return RunHidden(cmd, &code) && code == 0;
}

static void SetStartAtLogin(int on)
{
    wchar_t cmd[MAX_PATH + 200], xml[MAX_PATH], user[256], dom[128], name[128];
    DWORD code = 1;
    FILE *f;
    if (!on) {
        lstrcpyW(cmd, L"schtasks.exe /Delete /F /TN IziTemp");
        RunHidden(cmd, &code);
        return;
    }
    GetEnvironmentVariableW(L"USERDOMAIN", dom, 128);
    GetEnvironmentVariableW(L"USERNAME", name, 128);
    swprintf(user, 256, L"%ls\\%ls", dom, name);
    GetTempPathW(MAX_PATH, xml);
    lstrcatW(xml, L"izitemp_task.xml");
    f = _wfopen(xml, L"wb");
    if (!f) return;
    {
        /* No time limit, runs on battery, starts right at logon, highest privileges. */
        static wchar_t body[4096];
        unsigned short bom = 0xFEFF;
        swprintf(body, 4096,
            L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
            L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
            L"  <RegistrationInfo><Description>IziTemp: temperatures on the SPACE LCD</Description></RegistrationInfo>\r\n"
            L"  <Triggers><LogonTrigger><Enabled>true</Enabled><UserId>%ls</UserId></LogonTrigger></Triggers>\r\n"
            L"  <Principals><Principal id=\"Author\"><UserId>%ls</UserId>"
            L"<LogonType>InteractiveToken</LogonType><RunLevel>HighestAvailable</RunLevel></Principal></Principals>\r\n"
            L"  <Settings>\r\n"
            L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n"
            L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n"
            L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n"
            L"    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\r\n"
            L"    <Priority>5</Priority>\r\n"
            L"  </Settings>\r\n"
            L"  <Actions Context=\"Author\"><Exec><Command>%ls</Command></Exec></Actions>\r\n"
            L"</Task>\r\n", user, user, g_exe);
        fwrite(&bom, 2, 1, f);
        fwrite(body, sizeof(wchar_t), wcslen(body), f);
        fclose(f);
    }
    swprintf(cmd, MAX_PATH + 200, L"schtasks.exe /Create /F /TN IziTemp /XML \"%ls\"", xml);
    RunHidden(cmd, &code);
    DeleteFileW(xml);
    if (code != 0) Balloon(L"IziTemp", L"Could not create the start-at-login task.");
}

/* Start IziTemp again in about a minute, through the login task when there is one
   (administrator rights without a prompt), else directly. Used when an installer
   closes it. The waiting is done by a hidden cmd, which holds none of our files. */
static void RelaunchLater(void)
{
    static wchar_t cmd[MAX_PATH + 200];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    if (TaskExists())
        lstrcpyW(cmd, L"cmd.exe /c ping -n 61 127.0.0.1 >nul & schtasks.exe /Run /TN IziTemp");
    else
        swprintf(cmd, MAX_PATH + 200, L"cmd.exe /c ping -n 61 127.0.0.1 >nul & start \"\" \"%ls\"", g_exe);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

/* ======================================================================== */
/* Tray                                                                      */
/* ======================================================================== */
enum { ID_UPLOAD = 100, ID_VIDEO, ID_BLACK, ID_LOGIN, ID_EXIT, ID_SCREEN, ID_LAYOUT1, ID_LAYOUT2, ID_NAMES,
       ID_TEXT_AUTO, ID_TEXT_WHITE, ID_TEXT_BLACK, ID_SETTINGS, ID_BRIGHT = 200 };

static void SetScreen(int on, int level)
{
    if (level > 0) g_brightness = level;
    g_screenOn = on;
    SaveSettings();
    InterlockedExchange(&g_brightPending, 1);
}

static void UpdateTip(void)
{
    wchar_t c[16], g[16];
    if (g_curCpu > 0) swprintf(c, 16, L"%d\x00B0", g_curCpu); else lstrcpyW(c, L"--");
    if (g_curGpu > 0) swprintf(g, 16, L"%d\x00B0", g_curGpu); else lstrcpyW(g, L"--");
    if (g_status[0]) swprintf(g_nid.szTip, 128, L"IziTemp   %ls", g_status);
    else swprintf(g_nid.szTip, 128, L"IziTemp   CPU %ls   GPU %ls", c, g);
    g_nid.uFlags = NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

static void AddIcon(void)
{
    memset(&g_nid, 0, sizeof g_nid);
    g_nid.cbSize = sizeof g_nid;
    g_nid.hWnd = g_wnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAY;
    g_nid.hIcon = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1), IMAGE_ICON,
                                    GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    if (!g_nid.hIcon) g_nid.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
    lstrcpyW(g_nid.szTip, L"IziTemp");
    Shell_NotifyIconW(NIM_ADD, &g_nid);
    UpdateTip();
}

static void PickUpload(void)
{
    OPENFILENAMEW ofn;
    wchar_t file[MAX_PATH] = L"";
    if (g_uploadPending) return;
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    memset(&ofn, 0, sizeof ofn);
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = g_wnd;
    ofn.lpstrFilter = L"Pictures and videos\0*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.gif;*.mp4;*.mov;*.mkv;*.avi;*.webm\0All files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = L"IziTemp: picture or video for the cooler";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
        lstrcpynW(g_uploadFile, file, MAX_PATH);
        InterlockedExchange(&g_uploadPending, 1);
    }
}

/* ======================================================================== */
/* Settings window                                                           */
/* ======================================================================== */
enum { IZ_BRIGHT = 300, IZ_BRIGHTVAL, IZ_ROTATE, IZ_LAYOUT1, IZ_LAYOUT2, IZ_NAMES, IZ_ARCS, IZ_TEXT,
       IZ_BGVIDEO, IZ_BGBLACK, IZ_TEMPREF, IZ_TEMPVAL, IZ_WATTREF, IZ_WATTVAL, IZ_WARN, IZ_TURNNOTE,
       IZ_LOGIN, IZ_UPLOAD, IZ_CLOSE, IZ_PUMP, IZ_PUMPIN };

static HWND  g_settings;
static HFONT g_uiFont;
static int   g_dpi = 96;
static int S(int v) { return MulDiv(v, g_dpi, 96); }

static HWND Ctl(HWND p, const wchar_t *cls, const wchar_t *text, DWORD style, int x, int y, int w, int h, int id)
{
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h),
                             p, (HMENU)(ULONG_PTR)id, GetModuleHandleW(NULL), NULL);
    SendMessageW(c, WM_SETFONT, (WPARAM)g_uiFont, TRUE);
    return c;
}

static void SettingsRefreshTexts(HWND w)
{
    wchar_t t[64];
    int fast = g_tempEveryMs < 2000 || g_wattEveryMs < 5000;
    swprintf(t, 64, L"%d %%", g_brightness);
    SetDlgItemTextW(w, IZ_BRIGHTVAL, t);
    swprintf(t, 64, L"Temperatures: every %d s", g_tempEveryMs / 1000);
    SetDlgItemTextW(w, IZ_TEMPVAL, t);
    swprintf(t, 64, L"Power: every %d s", g_wattEveryMs / 1000);
    SetDlgItemTextW(w, IZ_WATTVAL, t);
    ShowWindow(GetDlgItem(w, IZ_WARN), fast ? SW_SHOW : SW_HIDE);
    ShowWindow(GetDlgItem(w, IZ_TURNNOTE), VideoNeedsReupload() ? SW_SHOW : SW_HIDE);
}

/* The fan inputs with their current speed, so the pump is easy to recognise. */
static void FillPumpInputs(HWND c)
{
    int i;
    SendMessageW(c, CB_RESETCONTENT, 0, 0);
    for (i = 0; i < 6; i++) {
        wchar_t t[48];
        int r = g_pioState == 1 ? ReadFanRpm(0, i) : -1;
        if (r > 0) swprintf(t, 48, L"Input %d (%d rpm)", i + 1, r);
        else swprintf(t, 48, L"Input %d", i + 1);
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)t);
    }
    SendMessageW(c, CB_SETCURSEL, g_pumpFan - 1, 0);
}

static void SettingsBuild(HWND w)
{
    HWND c;
    int y = 12;
    Ctl(w, L"STATIC", L"Brightness", 0, 16, y, 200, 20, 0);
    Ctl(w, L"STATIC", L"", SS_RIGHT, 300, y, 64, 20, IZ_BRIGHTVAL);
    c = Ctl(w, TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_NOTICKS | WS_TABSTOP, 10, y + 20, 360, 30, IZ_BRIGHT);
    SendMessageW(c, TBM_SETRANGE, TRUE, MAKELPARAM(1, 100));
    SendMessageW(c, TBM_SETPOS, TRUE, g_brightness);
    y += 62;

    Ctl(w, L"STATIC", L"Rotation", 0, 16, y + 4, 120, 20, 0);
    c = Ctl(w, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 160, y, 120, 200, IZ_ROTATE);
    SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)L"0\x00B0");
    SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)L"90\x00B0");
    SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)L"180\x00B0");
    SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)L"270\x00B0");
    SendMessageW(c, CB_SETCURSEL, g_rotation, 0);
    y += 34;

    Ctl(w, L"BUTTON", L"Layout 1: temperatures", BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP, 16, y, 340, 22, IZ_LAYOUT1);
    Ctl(w, L"BUTTON", L"Layout 2: temperatures + power", BS_AUTORADIOBUTTON, 16, y + 24, 340, 22, IZ_LAYOUT2);
    CheckDlgButton(w, g_layout == 1 ? IZ_LAYOUT1 : IZ_LAYOUT2, BST_CHECKED);
    y += 56;
    Ctl(w, L"BUTTON", L"Show hardware names", BS_AUTOCHECKBOX | WS_GROUP | WS_TABSTOP, 16, y, 340, 22, IZ_NAMES);
    CheckDlgButton(w, IZ_NAMES, g_showNames ? BST_CHECKED : BST_UNCHECKED);
    Ctl(w, L"BUTTON", L"Show temperature arcs", BS_AUTOCHECKBOX | WS_TABSTOP, 16, y + 24, 340, 22, IZ_ARCS);
    CheckDlgButton(w, IZ_ARCS, g_showArcs ? BST_CHECKED : BST_UNCHECKED);
    Ctl(w, L"BUTTON", L"Show pump speed", BS_AUTOCHECKBOX | WS_TABSTOP, 16, y + 48, 200, 22, IZ_PUMP);
    CheckDlgButton(w, IZ_PUMP, g_showPump ? BST_CHECKED : BST_UNCHECKED);
    c = Ctl(w, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 220, y + 46, 140, 200, IZ_PUMPIN);
    FillPumpInputs(c);
    EnableWindow(c, g_showPump);
    y += 84;

    Ctl(w, L"STATIC", L"Text colour", 0, 16, y + 4, 120, 20, 0);
    c = Ctl(w, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 160, y, 200, 200, IZ_TEXT);
    SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)L"Auto (from the video)");
    SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)L"White");
    SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)L"Black");
    SendMessageW(c, CB_SETCURSEL, g_textMode, 0);
    y += 36;

    Ctl(w, L"STATIC", L"Background", 0, 16, y + 2, 120, 20, 0);
    Ctl(w, L"BUTTON", L"Video", BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP, 160, y, 90, 22, IZ_BGVIDEO);
    Ctl(w, L"BUTTON", L"Black", BS_AUTORADIOBUTTON, 260, y, 90, 22, IZ_BGBLACK);
    CheckDlgButton(w, g_black ? IZ_BGBLACK : IZ_BGVIDEO, BST_CHECKED);
    y += 38;

    Ctl(w, L"STATIC", L"", 0, 16, y, 340, 20, IZ_TEMPVAL);
    c = Ctl(w, TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_AUTOTICKS | WS_TABSTOP | WS_GROUP, 10, y + 20, 360, 30, IZ_TEMPREF);
    SendMessageW(c, TBM_SETRANGE, TRUE, MAKELPARAM(1, 10));
    SendMessageW(c, TBM_SETPOS, TRUE, g_tempEveryMs / 1000);
    y += 54;
    Ctl(w, L"STATIC", L"", 0, 16, y, 340, 20, IZ_WATTVAL);
    c = Ctl(w, TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_AUTOTICKS | WS_TABSTOP, 10, y + 20, 360, 30, IZ_WATTREF);
    SendMessageW(c, TBM_SETRANGE, TRUE, MAKELPARAM(1, 10));
    SendMessageW(c, TBM_SETPOS, TRUE, g_wattEveryMs / 1000);
    y += 54;
    Ctl(w, L"STATIC", L"\x26A0 Faster refresh (below 2 s / 5 s) means more full redraws on the cooler. "
                      L"Probably harmless, but if the cooler stores them on its small memory card, "
                      L"it could wear it over time.", 0, 16, y, 350, 52, IZ_WARN);
    y += 56;
    Ctl(w, L"STATIC", L"This video was uploaded for the other orientation: the text turns now, "
                      L"upload the video again to turn it too.", 0, 16, y, 350, 36, IZ_TURNNOTE);
    y += 40;

    Ctl(w, L"BUTTON", L"Start at login", BS_AUTOCHECKBOX | WS_TABSTOP | WS_GROUP, 16, y, 340, 22, IZ_LOGIN);
    CheckDlgButton(w, IZ_LOGIN, TaskExists() ? BST_CHECKED : BST_UNCHECKED);
    y += 34;
    Ctl(w, L"BUTTON", L"Upload picture or video...", BS_PUSHBUTTON | WS_TABSTOP, 16, y, 200, 28, IZ_UPLOAD);
    Ctl(w, L"BUTTON", L"Close", BS_DEFPUSHBUTTON | WS_TABSTOP, 276, y, 90, 28, IZ_CLOSE);
    SettingsRefreshTexts(w);
}

static LRESULT CALLBACK SettingsProc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        SettingsBuild(w);
        return 0;
    case WM_CTLCOLORSTATIC:
        if ((HWND)lp == GetDlgItem(w, IZ_WARN) || (HWND)lp == GetDlgItem(w, IZ_TURNNOTE)) {
            SetTextColor((HDC)wp, RGB(190, 90, 0));
            SetBkMode((HDC)wp, TRANSPARENT);
            return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
        }
        break;
    case WM_HSCROLL: {
        int id = GetDlgCtrlID((HWND)lp), pos = (int)SendMessageW((HWND)lp, TBM_GETPOS, 0, 0);
        if (id == IZ_BRIGHT) { if (pos != g_brightness || !g_screenOn) SetScreen(1, pos); }
        else if (id == IZ_TEMPREF) { g_tempEveryMs = pos * 1000; SaveSettings(); }
        else if (id == IZ_WATTREF) { g_wattEveryMs = pos * 1000; SaveSettings(); }
        SettingsRefreshTexts(w);
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        int on = IsDlgButtonChecked(w, id) == BST_CHECKED;
        switch (id) {
        case IZ_ROTATE:
            if (code == CBN_SELCHANGE) {
                g_rotation = (int)SendMessageW((HWND)lp, CB_GETCURSEL, 0, 0) & 3;
                SaveSettings();
                InterlockedExchange(&g_reconnect, 1);       /* resends the flip and overlay */
            }
            break;
        case IZ_TEXT:
            if (code == CBN_SELCHANGE) {
                g_textMode = (int)SendMessageW((HWND)lp, CB_GETCURSEL, 0, 0);
                if (g_textMode < 0 || g_textMode > 2) g_textMode = 0;
                SaveSettings(); UpdateTextColor();
            }
            break;
        case IZ_LAYOUT1: case IZ_LAYOUT2:
            g_layout = id == IZ_LAYOUT1 ? 1 : 2; SaveSettings(); InterlockedExchange(&g_layoutDirty, 1); break;
        case IZ_NAMES: g_showNames = on; SaveSettings(); InterlockedExchange(&g_layoutDirty, 1); break;
        case IZ_ARCS:  g_showArcs = on;  SaveSettings(); InterlockedExchange(&g_layoutDirty, 1); break;
        case IZ_PUMP:
            if (on) {
                if (g_pioState == -1) g_pioState = 0;      /* PawnIO may have been installed since */
                if (!InitFanSensor()) {
                    CheckDlgButton(w, IZ_PUMP, BST_UNCHECKED);
                    if (g_pioState == -1)
                        MessageBoxW(w, L"Pump speed needs the PawnIO driver.\n\n"
                                       L"Install it from https://pawnio.eu, then turn this option on again.",
                                    L"IziTemp", MB_OK | MB_ICONWARNING);
                    else
                        MessageBoxW(w, L"IziTemp could not read the fan speeds on this motherboard.",
                                    L"IziTemp", MB_OK | MB_ICONWARNING);
                    break;
                }
                FillPumpInputs(GetDlgItem(w, IZ_PUMPIN));
            }
            g_showPump = on;
            EnableWindow(GetDlgItem(w, IZ_PUMPIN), on);
            SaveSettings(); InterlockedExchange(&g_layoutDirty, 1);
            break;
        case IZ_PUMPIN:
            if (code == CBN_SELCHANGE) {
                g_pumpFan = (int)SendMessageW((HWND)lp, CB_GETCURSEL, 0, 0) + 1;
                if (g_pumpFan < 1 || g_pumpFan > 6) g_pumpFan = 1;
                SaveSettings(); InterlockedExchange(&g_layoutDirty, 1);
            }
            break;
        case IZ_BGVIDEO: case IZ_BGBLACK: {
            int black = id == IZ_BGBLACK;
            if (black != g_black) { g_black = black; SaveSettings(); InterlockedExchange(&g_reconnect, 1); }
            break;
        }
        case IZ_LOGIN:
            SetStartAtLogin(on);
            CheckDlgButton(w, IZ_LOGIN, TaskExists() ? BST_CHECKED : BST_UNCHECKED);
            break;
        case IZ_UPLOAD: PickUpload(); break;
        case IZ_CLOSE: case IDCANCEL: DestroyWindow(w); break;
        }
        SettingsRefreshTexts(w);
        return 0;
    }
    case WM_CLOSE:
        DestroyWindow(w);
        return 0;
    case WM_DESTROY:
        g_settings = NULL;
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

static void OpenSettings(void)
{
    static int registered;
    RECT r;
    HDC dc;
    if (g_settings) { ShowWindow(g_settings, SW_SHOWNORMAL); SetForegroundWindow(g_settings); return; }
    if (!registered) {
        WNDCLASSW wc;
        INITCOMMONCONTROLSEX icc;
        icc.dwSize = sizeof icc; icc.dwICC = ICC_BAR_CLASSES | ICC_STANDARD_CLASSES;
        InitCommonControlsEx(&icc);
        memset(&wc, 0, sizeof wc);
        wc.lpfnWndProc = SettingsProc;
        wc.hInstance = GetModuleHandleW(NULL);
        wc.lpszClassName = L"IziTempSettings";
        wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
        wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
        wc.hIcon = LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1));
        RegisterClassW(&wc);
        registered = 1;
    }
    dc = GetDC(NULL);
    g_dpi = GetDeviceCaps(dc, LOGPIXELSY);
    ReleaseDC(NULL, dc);
    if (!g_uiFont)
        g_uiFont = CreateFontW(-MulDiv(9, g_dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                               CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    r.left = 0; r.top = 0; r.right = S(380); r.bottom = S(648);
    AdjustWindowRect(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
    g_settings = CreateWindowExW(0, L"IziTempSettings", L"IziTemp settings",
                                 WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                                 CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
                                 NULL, NULL, GetModuleHandleW(NULL), NULL);
    ShowWindow(g_settings, SW_SHOWNORMAL);
    SetForegroundWindow(g_settings);
}

static void ShowMenu(void)
{
    HMENU m = CreatePopupMenu();
    POINT pt;
    wchar_t head[64];
    if (g_curCpu > 0 && g_curGpu > 0)
        swprintf(head, 64, L"CPU %d\x00B0 %d W   GPU %d\x00B0 %d W", g_curCpu, g_cpuW, g_curGpu, g_gpuW);
    else lstrcpyW(head, L"IziTemp");
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, head);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, ID_SETTINGS, L"Settings...");
    AppendMenuW(m, MF_STRING | (g_uploadPending ? MF_GRAYED : 0), ID_UPLOAD,
                g_uploadPending ? L"Uploading..." : L"Upload picture or video...");
    AppendMenuW(m, MF_STRING | (!g_screenOn ? MF_CHECKED : 0), ID_SCREEN, L"Screen off");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, ID_EXIT, L"Exit");
    GetCursorPos(&pt);
    SetForegroundWindow(g_wnd);
    switch (TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, g_wnd, NULL)) {
    case ID_SETTINGS: OpenSettings(); break;
    case ID_UPLOAD:   PickUpload(); break;
    case ID_SCREEN:   SetScreen(!g_screenOn, 0); break;
    case ID_EXIT: {   /* dark screen first (same as at shutdown), then quit */
        DWORD t0 = GetTickCount();
        InterlockedExchange(&g_quitting, 1);
        InterlockedExchange(&g_ending, 1);
        while (!g_endDone && GetTickCount() - t0 < 2000) Sleep(20);
        PostMessageW(g_wnd, WM_CLOSE, 0, 0);
        break;
    }
    }
    PostMessageW(g_wnd, WM_NULL, 0, 0);
    DestroyMenu(m);
}

static LRESULT CALLBACK WndProc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == g_taskbarCreated && msg) { AddIcon(); return 0; }   /* Explorer restarted */
    switch (msg) {
    case WM_TRAY:
        if (LOWORD(lp) == WM_LBUTTONDBLCLK) SetScreen(!g_screenOn, 0);   /* quick on/off */
        else if (LOWORD(lp) == WM_RBUTTONUP) ShowMenu();
        return 0;
    case WM_STATUS:
        UpdateTip();
        return 0;
    case WM_BALLOON:
        g_nid.uFlags = NIF_INFO;
        lstrcpynW(g_nid.szInfoTitle, g_balloonTitle, 64);
        lstrcpynW(g_nid.szInfo, g_balloonText, 256);
        g_nid.dwInfoFlags = NIIF_NONE | NIIF_NOSOUND;
        Shell_NotifyIconW(NIM_MODIFY, &g_nid);
        return 0;
    case WM_QUERYENDSESSION:
    case WM_ENDSESSION: {
        DWORD t0 = GetTickCount();
        /* Not Windows going down, but an installer (e.g. an NVIDIA driver update, which
           replaces the GPU sensor library) asking running programs to close. Close, leave
           the cooler as it is, and come back by ourselves a minute later. */
        if ((lp & ENDSESSION_CLOSEAPP) && !GetSystemMetrics(0x2000 /* SM_SHUTTINGDOWN */)) {
            if (msg == WM_ENDSESSION && wp) {
                Log("An installer asked IziTemp to close (driver update?): back in about a minute");
                RelaunchLater();
                ExitProcess(1);
            }
            return msg == WM_QUERYENDSESSION ? TRUE : 0;
        }
        if (msg == WM_ENDSESSION && !wp) {              /* shutdown was cancelled */
            InterlockedExchange(&g_ending, 0); InterlockedExchange(&g_endDone, 0);
            InterlockedExchange(&g_brightPending, 1);  /* light it up again */
            return 0;
        }
        InterlockedExchange(&g_ending, 1);
        while (!g_endDone && GetTickCount() - t0 < 2000) Sleep(20);
        return msg == WM_QUERYENDSESSION ? TRUE : 0;
    }
    case WM_CLOSE:
        DestroyWindow(w);
        return 0;
    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmdLine, int show)
{
    WNDCLASSW wc;
    MSG m;
    HANDLE worker;
    wchar_t *slash;
    (void)prev; (void)cmdLine; (void)show;

    CreateMutexW(NULL, TRUE, L"IziTemp.single");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(NULL, L"IziTemp is already running (see the tray).", L"IziTemp", MB_OK | MB_ICONINFORMATION);
        return 0;
    }

    GetModuleFileNameW(NULL, g_exe, MAX_PATH);
    lstrcpyW(g_dir, g_exe);
    slash = wcsrchr(g_dir, L'\\');
    if (slash) *slash = 0;
    swprintf(g_ini, MAX_PATH, L"%ls\\izitemp.ini", g_dir);
    swprintf(g_logPath, MAX_PATH, L"%ls\\izitemp.log", g_dir);
    DeleteFileW(g_logPath);
    Log("IziTemp started");
    LoadSettings();

    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"IziTempTray";
    RegisterClassW(&wc);
    g_wnd = CreateWindowExW(0, L"IziTempTray", L"IziTemp", 0, 0, 0, 0, 0, NULL, NULL, inst, NULL);
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    AddIcon();

    worker = CreateThread(NULL, 0, Worker, NULL, 0, NULL);
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    InterlockedExchange(&g_quit, 1);
    if (worker) WaitForSingleObject(worker, 5000);
    return 0;
}
