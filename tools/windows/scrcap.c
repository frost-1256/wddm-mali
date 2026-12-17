// SPDX-License-Identifier: GPL-2.0
//
// scrcap: what the screen shows, as a BMP, from an SSH session.
//
//   scrcap.exe gdi <out.bmp>      the input desktop through GDI (run it in
//                                 the user's session: a scheduled task with
//                                 an Interactive principal)
//   scrcap.exe dup <out.bmp>      the first output through DXGI desktop
//                                 duplication (also in the user's session)
//   scrcap.exe system <out.bmp>   from a SYSTEM process (a scheduled task as
//                                 SYSTEM): starts "scrcap gdi" as SYSTEM in
//                                 the console session on the Winlogon
//                                 desktop, which can also read the logon and
//                                 lock screens, and waits for it
//   scrcap.exe key <vk>           a key press and release on the input desktop
//   scrcap.exe systemkey <vk>     the same from SYSTEM, on the Winlogon desktop
//                                 (Space takes the lock screen to the logon tiles)
//
// Exit code 0 when the file was written.
//
#define COBJMACROS
#include <windows.h>
#include <wtsapi32.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdio.h>
#include <stdlib.h>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxguid.lib")

static int save(const char *path, const void *bgra, int w, int h, int pitch)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        printf("cannot write %s\n", path);
        return 1;
    }
    BITMAPFILEHEADER fh = {0};
    BITMAPINFOHEADER ih = {0};
    ih.biSize = sizeof(ih), ih.biWidth = w, ih.biHeight = -h, ih.biPlanes = 1, ih.biBitCount = 32;
    fh.bfType = 0x4d42, fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + (DWORD)w * h * 4;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    for (int y = 0; y < h; y++)
        fwrite((const BYTE *)bgra + (size_t)y * pitch, 4, w, f);
    fclose(f);
    printf("%s: %dx%d\n", path, w, h);
    return 0;
}

static int gdi(const char *path)
{
    HDESK d = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (d && !SetThreadDesktop(d))
        printf("SetThreadDesktop: %lu\n", GetLastError());
    if (d) {
        char name[64] = "";
        GetUserObjectInformationA(d, UOI_NAME, name, sizeof(name), NULL);
        printf("input desktop: %s\n", name);
    } else {
        printf("OpenInputDesktop: %lu\n", GetLastError());
    }
    SetProcessDPIAware();
    int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
    HDC s = GetDC(NULL), m = CreateCompatibleDC(s);
    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w, bi.bmiHeader.biHeight = -h, bi.bmiHeader.biPlanes = 1, bi.bmiHeader.biBitCount = 32;
    void *bits = NULL;
    HBITMAP b = CreateDIBSection(s, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!b || !bits) {
        printf("CreateDIBSection failed\n");
        return 1;
    }
    SelectObject(m, b);
    if (!BitBlt(m, 0, 0, w, h, s, 0, 0, SRCCOPY | CAPTUREBLT)) {
        printf("BitBlt: %lu\n", GetLastError());
        return 1;
    }
    GdiFlush();
    return save(path, bits, w, h, w * 4);
}

static int dup(const char *path)
{
    IDXGIFactory1 *fac;
    IDXGIAdapter1 *a;
    IDXGIOutput *o;
    IDXGIOutput1 *o1;
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    IDXGIOutputDuplication *dd;
    HRESULT hr;
    SetProcessDPIAware();
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac)))
        return 1;
    for (UINT i = 0;; i++) {
        if (IDXGIFactory1_EnumAdapters1(fac, i, &a) != S_OK) {
            printf("no adapter with an output\n");
            return 1;
        }
        if (IDXGIAdapter1_EnumOutputs(a, 0, &o) == S_OK)
            break;
        IDXGIAdapter1_Release(a);
    }
    hr = D3D11CreateDevice((IDXGIAdapter *)a, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &dev,
                           NULL, &ctx);
    if (FAILED(hr)) {
        printf("D3D11CreateDevice: 0x%08lx\n", hr);
        return 1;
    }
    IDXGIOutput_QueryInterface(o, &IID_IDXGIOutput1, (void **)&o1);
    hr = IDXGIOutput1_DuplicateOutput(o1, (IUnknown *)dev, &dd);
    if (FAILED(hr)) {
        printf("DuplicateOutput: 0x%08lx\n", hr);
        return 1;
    }
    // The first frame can be empty; take a few.
    ID3D11Texture2D *last = NULL;
    for (int i = 0; i < 10; i++) {
        DXGI_OUTDUPL_FRAME_INFO fi;
        IDXGIResource *r;
        hr = IDXGIOutputDuplication_AcquireNextFrame(dd, 500, &fi, &r);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT)
            continue;
        if (FAILED(hr)) {
            printf("AcquireNextFrame: 0x%08lx\n", hr);
            break;
        }
        ID3D11Texture2D *t;
        IDXGIResource_QueryInterface(r, &IID_ID3D11Texture2D, (void **)&t);
        D3D11_TEXTURE2D_DESC d;
        ID3D11Texture2D_GetDesc(t, &d);
        if (!last) {
            D3D11_TEXTURE2D_DESC sd = d;
            sd.Usage = D3D11_USAGE_STAGING, sd.BindFlags = 0, sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            sd.MiscFlags = 0;
            ID3D11Device_CreateTexture2D(dev, &sd, NULL, &last);
        }
        ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)last, (ID3D11Resource *)t);
        ID3D11Texture2D_Release(t);
        IDXGIResource_Release(r);
        IDXGIOutputDuplication_ReleaseFrame(dd);
        if (fi.LastPresentTime.QuadPart && i >= 2)
            break;
    }
    if (!last) {
        printf("no frame\n");
        return 1;
    }
    D3D11_TEXTURE2D_DESC d;
    ID3D11Texture2D_GetDesc(last, &d);
    D3D11_MAPPED_SUBRESOURCE m;
    hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)last, 0, D3D11_MAP_READ, 0, &m);
    if (FAILED(hr)) {
        printf("Map: 0x%08lx\n", hr);
        return 1;
    }
    printf("format %d\n", d.Format);
    return save(path, m.pData, d.Width, d.Height, m.RowPitch);
}

static int enable(const char *priv)
{
    HANDLE t;
    TOKEN_PRIVILEGES tp = {1};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t))
        return 0;
    LookupPrivilegeValueA(NULL, priv, &tp.Privileges[0].Luid);
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    AdjustTokenPrivileges(t, FALSE, &tp, 0, NULL, NULL);
    CloseHandle(t);
    return GetLastError() == ERROR_SUCCESS;
}

static int key(const char *vk)
{
    HDESK d = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (d)
        SetThreadDesktop(d);
    INPUT in[2] = {0};
    in[0].type = in[1].type = INPUT_KEYBOARD;
    in[0].ki.wVk = in[1].ki.wVk = (WORD)strtoul(vk, NULL, 0);
    in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    UINT n = SendInput(2, in, sizeof(INPUT));
    printf("SendInput: %u\n", n);
    return n == 2 ? 0 : 1;
}

static int system_(const char *mode, const char *path)
{
    HANDLE t, p;
    DWORD sess = WTSGetActiveConsoleSessionId();
    enable("SeTcbPrivilege");
    enable("SeAssignPrimaryTokenPrivilege");
    enable("SeIncreaseQuotaPrivilege");
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &t) ||
        !DuplicateTokenEx(t, TOKEN_ALL_ACCESS, NULL, SecurityImpersonation, TokenPrimary, &p)) {
        printf("token: %lu\n", GetLastError());
        return 1;
    }
    if (!SetTokenInformation(p, TokenSessionId, &sess, sizeof(sess))) {
        printf("SetTokenInformation(session %lu): %lu (run as SYSTEM)\n", sess, GetLastError());
        return 1;
    }
    char exe[MAX_PATH], cmd[2 * MAX_PATH + 16];
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    snprintf(cmd, sizeof(cmd), "\"%s\" %s \"%s\"", exe, mode, path);
    STARTUPINFOA si = {sizeof(si)};
    si.lpDesktop = "winsta0\\winlogon";
    PROCESS_INFORMATION pi;
    if (!CreateProcessAsUserA(p, NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        printf("CreateProcessAsUser: %lu\n", GetLastError());
        return 1;
    }
    WaitForSingleObject(pi.hProcess, 30000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    printf("session %lu: exit %lu\n", sess, code);
    return (int)code;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 3) {
        printf("usage: scrcap gdi|dup|system out.bmp\n");
        return 2;
    }
    if (!strcmp(argv[1], "gdi"))
        return gdi(argv[2]);
    if (!strcmp(argv[1], "dup"))
        return dup(argv[2]);
    if (!strcmp(argv[1], "system"))
        return system_("gdi", argv[2]);
    if (!strcmp(argv[1], "key"))
        return key(argv[2]);
    if (!strcmp(argv[1], "systemkey"))
        return system_("key", argv[2]);
    printf("unknown mode %s\n", argv[1]);
    return 2;
}
