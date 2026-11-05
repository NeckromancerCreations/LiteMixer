// LiteMixer: lightweight Windows audio control panel with AI noise reduction.
// Runs as a normal user (no admin). Native Win32 + Core Audio + RNNoise.
#define WIN32_LEAN_AND_MEAN
#ifndef UNICODE
#define UNICODE
#endif
#define _UNICODE
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <propsys.h>
#include <mmreg.h>
#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <mutex>
#include <cmath>
#include <cstdio>

extern "C" {
#include "rnnoise.h"
}

#define APP_NAME L"LiteMixer"
#define APP_VER  L"1.1"

// ---------------------------------------------------------------- GUIDs
static const CLSID CLSID_MMDevEnum = {0xBCDE0395,0xE52F,0x467C,{0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E}};
static const IID IID_IMMDevEnum   = {0xA95664D2,0x9614,0x4F35,{0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6}};
static const IID IID_EndpointVol  = {0x5CDF2C82,0x841E,0x4546,{0x97,0x22,0x0C,0xF7,0x40,0x78,0x22,0x9A}};
static const IID IID_SessMgr2     = {0x77AA99A0,0x1BD6,0x484F,{0x8B,0xC7,0x2C,0x65,0x4C,0x9A,0x9B,0x6F}};
static const IID IID_SessCtl2     = {0xBFB7FF88,0x7239,0x4FC9,{0x8F,0xA2,0x07,0xC9,0x50,0xBE,0x9C,0x6D}};
static const IID IID_SimpleVol    = {0x87CE5498,0x68D6,0x44E5,{0x92,0x15,0x6D,0xA4,0x7E,0xF8,0x83,0xD8}};
static const IID IID_AudioClient  = {0x1CB9AD4C,0xDBFA,0x4C32,{0xB1,0x78,0xC2,0xF5,0x68,0xA7,0x03,0xB2}};
static const IID IID_CaptureCl    = {0xC8ADBD64,0xE71E,0x48A0,{0xA4,0xDE,0x18,0x5C,0x39,0x5C,0xD3,0x17}};
static const IID IID_RenderCl     = {0xF294ACFC,0x3146,0x4483,{0xA7,0xBF,0xAD,0xDC,0xA7,0xC2,0x60,0xE2}};
static const IID IID_NotifyClient = {0x7991EEC9,0x7E89,0x4D85,{0x83,0x90,0x6C,0x70,0x3C,0xEC,0x60,0xC0}};
static const GUID SUBTYPE_FLOAT   = {0x00000003,0x0000,0x0010,{0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71}};
static const PROPERTYKEY PK_FriendlyName = {{0xA45C254E,0xDF1C,0x4EFD,{0x80,0x20,0x67,0xD1,0x46,0xA8,0x50,0xE0}},14};

// IPolicyConfig (undocumented, used by every "switch default device" tool; works without admin)
static const CLSID CLSID_PolicyConfig = {0x870AF99C,0x171D,0x4F9E,{0xAF,0x0C,0xE6,0x3D,0xF4,0x0C,0x2B,0xC9}};
static const IID   IID_PolicyConfig   = {0xF8679F50,0x850A,0x41CF,{0x9C,0x72,0x43,0x0F,0x29,0x02,0x90,0xC8}};
struct IPolicyConfig : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR, ERole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

// ---------------------------------------------------------------- helpers
template<class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }
static int gDpi = 96;
static int S(int v) { return MulDiv(v, gDpi, 96); }

struct Dev { std::wstring id, name; };

static std::wstring DevName(IMMDevice* d) {
    std::wstring r = L"(unknown device)";
    IPropertyStore* ps = nullptr;
    if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps))) {
        PROPVARIANT v; PropVariantInit(&v);
        if (SUCCEEDED(ps->GetValue(PK_FriendlyName, &v)) && v.vt == VT_LPWSTR) r = v.pwszVal;
        PropVariantClear(&v); ps->Release();
    }
    return r;
}

static std::wstring DevId(IMMDevice* d) {
    std::wstring r; LPWSTR s = nullptr;
    if (SUCCEEDED(d->GetId(&s))) { r = s; CoTaskMemFree(s); }
    return r;
}

static std::vector<Dev> ListDevices(IMMDeviceEnumerator* en, EDataFlow flow) {
    std::vector<Dev> out;
    IMMDeviceCollection* c = nullptr;
    if (FAILED(en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &c))) return out;
    UINT n = 0; c->GetCount(&n);
    for (UINT i = 0; i < n; i++) {
        IMMDevice* d = nullptr;
        if (SUCCEEDED(c->Item(i, &d))) { out.push_back({DevId(d), DevName(d)}); d->Release(); }
    }
    c->Release();
    return out;
}

static std::wstring DefaultId(IMMDeviceEnumerator* en, EDataFlow flow, ERole role) {
    IMMDevice* d = nullptr; std::wstring r;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(flow, role, &d))) { r = DevId(d); d->Release(); }
    return r;
}

static bool SetDefaultDevice(const std::wstring& id, bool comms) {
    IPolicyConfig* pc = nullptr;
    if (FAILED(CoCreateInstance(CLSID_PolicyConfig, nullptr, CLSCTX_ALL, IID_PolicyConfig, (void**)&pc))) return false;
    bool ok;
    if (comms) ok = SUCCEEDED(pc->SetDefaultEndpoint(id.c_str(), eCommunications));
    else ok = SUCCEEDED(pc->SetDefaultEndpoint(id.c_str(), eConsole)) &&
              SUCCEEDED(pc->SetDefaultEndpoint(id.c_str(), eMultimedia));
    pc->Release();
    return ok;
}

static std::wstring ProcName(DWORD pid) {
    std::wstring r = L"PID " + std::to_wstring(pid);
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h) {
        wchar_t buf[MAX_PATH]; DWORD sz = MAX_PATH;
        if (QueryFullProcessImageNameW(h, 0, buf, &sz)) {
            std::wstring p = buf; size_t s = p.find_last_of(L'\\');
            if (s != std::wstring::npos) p = p.substr(s + 1);
            if (p.size() > 4 && _wcsicmp(p.c_str() + p.size() - 4, L".exe") == 0) p.resize(p.size() - 4);
            r = p;
        }
        CloseHandle(h);
    }
    return r;
}

// ---------------------------------------------------------------- per app routing
// Windows' own "App volume and device preferences" feature, via the internal
// AudioPolicyConfig WinRT factory (the same one EarTrumpet uses). No admin needed.
typedef void* RtStr;
typedef HRESULT (WINAPI *PFN_RoGetActivationFactory)(RtStr, REFIID, void**);
typedef HRESULT (WINAPI *PFN_WindowsCreateString)(PCWSTR, UINT32, RtStr*);
typedef HRESULT (WINAPI *PFN_WindowsDeleteString)(RtStr);
typedef PCWSTR  (WINAPI *PFN_WindowsGetStringRawBuffer)(RtStr, UINT32*);
typedef HRESULT (STDMETHODCALLTYPE *PFN_SetPersisted)(void*, UINT32, EDataFlow, ERole, RtStr);
typedef HRESULT (STDMETHODCALLTYPE *PFN_GetPersisted)(void*, UINT32, EDataFlow, ERole, RtStr*);
typedef HRESULT (STDMETHODCALLTYPE *PFN_ClearPersisted)(void*);

static struct {
    bool tried = false;
    void* factory = nullptr;
    PFN_WindowsCreateString create = nullptr;
    PFN_WindowsDeleteString del = nullptr;
    PFN_WindowsGetStringRawBuffer raw = nullptr;
} gRoute;

static void* RouteFactory() {
    if (gRoute.tried) return gRoute.factory;
    gRoute.tried = true;
    HMODULE cb = LoadLibraryW(L"combase.dll");
    if (!cb) return nullptr;
    auto ro = (PFN_RoGetActivationFactory)GetProcAddress(cb, "RoGetActivationFactory");
    gRoute.create = (PFN_WindowsCreateString)GetProcAddress(cb, "WindowsCreateString");
    gRoute.del = (PFN_WindowsDeleteString)GetProcAddress(cb, "WindowsDeleteString");
    gRoute.raw = (PFN_WindowsGetStringRawBuffer)GetProcAddress(cb, "WindowsGetStringRawBuffer");
    if (!ro || !gRoute.create || !gRoute.del || !gRoute.raw) return nullptr;
    const wchar_t* cls = L"Windows.Media.Internal.AudioPolicyConfig";
    RtStr h = nullptr;
    if (FAILED(gRoute.create(cls, (UINT32)wcslen(cls), &h))) return nullptr;
    static const IID iidNew = {0xAB3D4648,0xE242,0x459F,{0xB0,0x2F,0x54,0x1C,0x70,0x30,0x63,0x24}}; // Win10 21H2+ / Win11
    static const IID iidOld = {0x2A59116D,0x6C4F,0x45E0,{0xA7,0x4F,0x70,0x7E,0x3F,0xEF,0x92,0x58}}; // Win10 1803 to 21H1
    if (FAILED(ro(h, iidNew, &gRoute.factory))) {
        gRoute.factory = nullptr;
        if (FAILED(ro(h, iidOld, &gRoute.factory))) gRoute.factory = nullptr;
    }
    gRoute.del(h);
    return gRoute.factory;
}

static const wchar_t* kRenderIface = L"#{e6327cad-dcec-4949-ae8a-991e976a79d2}";

static bool RouteApp(DWORD pid, const std::wstring& devId) {
    void* f = RouteFactory(); if (!f) return false;
    void** vt = *(void***)f;
    auto set = (PFN_SetPersisted)vt[25];
    RtStr h = nullptr;
    if (!devId.empty()) {
        std::wstring full = L"\\\\?\\SWD#MMDEVAPI#" + devId + kRenderIface;
        if (FAILED(gRoute.create(full.c_str(), (UINT32)full.size(), &h))) return false;
    }
    bool ok = SUCCEEDED(set(f, pid, eRender, eMultimedia, h)) && SUCCEEDED(set(f, pid, eRender, eConsole, h));
    if (h) gRoute.del(h);
    return ok;
}

static std::wstring AppRoute(DWORD pid) {
    void* f = RouteFactory(); if (!f) return L"";
    void** vt = *(void***)f;
    auto get = (PFN_GetPersisted)vt[26];
    RtStr h = nullptr; std::wstring r;
    if (SUCCEEDED(get(f, pid, eRender, eMultimedia, &h)) && h) {
        UINT32 len = 0; PCWSTR s = gRoute.raw(h, &len);
        if (s) r.assign(s, len);
        gRoute.del(h);
    }
    return r;
}

static bool ClearAllRoutes() {
    void* f = RouteFactory(); if (!f) return false;
    void** vt = *(void***)f;
    return SUCCEEDED(((PFN_ClearPersisted)vt[27])(f));
}

// ---------------------------------------------------------------- noise reduction engine
#define WM_APP_NRSTATUS (WM_APP + 2)
static HWND gMain = nullptr;

class NoiseEngine {
public:
    std::atomic<float> strength{1.0f};   // 0..1 wet mix
    std::atomic<float> gate{0.0f};       // 0 = off, else VAD threshold
    std::atomic<int> inLevel{0}, outLevel{0}; // 0..100 meters
    std::atomic<bool> running{false};

    bool Start(const std::wstring& mic, const std::wstring& out) {
        Stop();
        micId = mic; outId = out;
        stopFlag = false; running = true;
        th = std::thread([this] { Run(); });
        return true;
    }
    void Stop() {
        stopFlag = true;
        if (th.joinable()) th.join();
        running = false; inLevel = 0; outLevel = 0;
    }
private:
    std::wstring micId, outId;
    std::atomic<bool> stopFlag{false};
    std::thread th;

    static void Status(const wchar_t* fmt, HRESULT hr = 0) {
        wchar_t* s = new wchar_t[256];
        swprintf(s, 256, fmt, (unsigned)hr);
        if (!PostMessageW(gMain, WM_APP_NRSTATUS, 0, (LPARAM)s)) delete[] s;
    }
    static int Meter(float peak) {
        if (peak < 1e-6f) return 0;
        float db = 20.0f * log10f(peak);
        int v = (int)((db + 60.0f) * 100.0f / 60.0f);
        return v < 0 ? 0 : (v > 100 ? 100 : v);
    }
    void Run() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        IMMDeviceEnumerator* en = nullptr; IMMDevice *dIn = nullptr, *dOut = nullptr;
        IAudioClient *cIn = nullptr, *cOut = nullptr;
        IAudioCaptureClient* cap = nullptr; IAudioRenderClient* ren = nullptr;
        HANDLE evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        DenoiseState* st = rnnoise_create(nullptr);
        HRESULT hr;
        UINT32 outFrames = 0;
        std::vector<float> fifo; fifo.reserve(48000);
        float inBuf[480]; int inCount = 0;
        float prevDry[480] = {0};
        float gateGain = 1.0f; int hold = 0;

        WAVEFORMATEXTENSIBLE wf = {};
        wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        wf.Format.nChannels = 1; wf.Format.nSamplesPerSec = 48000;
        wf.Format.wBitsPerSample = 32; wf.Format.nBlockAlign = 4;
        wf.Format.nAvgBytesPerSec = 48000 * 4; wf.Format.cbSize = 22;
        wf.Samples.wValidBitsPerSample = 32; wf.dwChannelMask = SPEAKER_FRONT_CENTER;
        wf.SubFormat = SUBTYPE_FLOAT;
        const DWORD conv = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

        if (FAILED(hr = CoCreateInstance(CLSID_MMDevEnum, nullptr, CLSCTX_ALL, IID_IMMDevEnum, (void**)&en))) { Status(L"Error: audio system unavailable (0x%08X)", hr); goto done; }
        if (FAILED(hr = en->GetDevice(micId.c_str(), &dIn))) { Status(L"Error: microphone not found (0x%08X)", hr); goto done; }
        if (FAILED(hr = en->GetDevice(outId.c_str(), &dOut))) { Status(L"Error: output device not found (0x%08X)", hr); goto done; }
        if (FAILED(hr = dIn->Activate(IID_AudioClient, CLSCTX_ALL, nullptr, (void**)&cIn))) { Status(L"Error opening mic (0x%08X)", hr); goto done; }
        if (FAILED(hr = cIn->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK | conv, 200000, 0, (WAVEFORMATEX*)&wf, nullptr))) { Status(L"Error starting mic (0x%08X). Check Windows mic privacy settings.", hr); goto done; }
        if (FAILED(hr = cIn->SetEventHandle(evt))) { Status(L"Error (0x%08X)", hr); goto done; }
        if (FAILED(hr = cIn->GetService(IID_CaptureCl, (void**)&cap))) { Status(L"Error (0x%08X)", hr); goto done; }
        if (FAILED(hr = dOut->Activate(IID_AudioClient, CLSCTX_ALL, nullptr, (void**)&cOut))) { Status(L"Error opening output (0x%08X)", hr); goto done; }
        if (FAILED(hr = cOut->Initialize(AUDCLNT_SHAREMODE_SHARED, conv, 1000000, 0, (WAVEFORMATEX*)&wf, nullptr))) { Status(L"Error starting output (0x%08X)", hr); goto done; }
        if (FAILED(hr = cOut->GetBufferSize(&outFrames))) goto done;
        if (FAILED(hr = cOut->GetService(IID_RenderCl, (void**)&ren))) { Status(L"Error (0x%08X)", hr); goto done; }
        {   // prefill 20 ms of silence to absorb jitter
            BYTE* p = nullptr;
            if (SUCCEEDED(ren->GetBuffer(960, &p))) ren->ReleaseBuffer(960, AUDCLNT_BUFFERFLAGS_SILENT);
        }
        cOut->Start(); cIn->Start();
        Status(L"Running");

        while (!stopFlag) {
            WaitForSingleObject(evt, 100);
            UINT32 pk = 0;
            float inPeak = -1, outPeak = -1;
            while (SUCCEEDED(hr = cap->GetNextPacketSize(&pk)) && pk > 0) {
                BYTE* data; UINT32 n; DWORD flags;
                if (FAILED(hr = cap->GetBuffer(&data, &n, &flags, nullptr, nullptr))) break;
                const float* s = (const float*)data;
                bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
                for (UINT32 i = 0; i < n; i++) {
                    inBuf[inCount++] = silent ? 0.0f : s[i];
                    if (inCount == 480) {
                        inCount = 0;
                        float x[480], dry[480], ip = 0, op = 0;
                        for (int k = 0; k < 480; k++) { dry[k] = inBuf[k]; x[k] = inBuf[k] * 32768.0f; ip = fmaxf(ip, fabsf(inBuf[k])); }
                        float vad = rnnoise_process_frame(st, x, x);
                        float w = strength.load(), g = gate.load();
                        if (g > 0.0f) { if (vad >= g) hold = 25; else if (hold > 0) hold--; }
                        float target = (g <= 0.0f || hold > 0) ? 1.0f : 0.0f;
                        for (int k = 0; k < 480; k++) {
                            gateGain += (target - gateGain) * (target > gateGain ? 0.01f : 0.0008f);
                            // RNNoise output lags input by one frame, so mix with the previous dry frame
                            float y = (w * (x[k] / 32768.0f) + (1.0f - w) * prevDry[k]) * gateGain;
                            y = y > 1.0f ? 1.0f : (y < -1.0f ? -1.0f : y);
                            fifo.push_back(y); op = fmaxf(op, fabsf(y));
                        }
                        memcpy(prevDry, dry, sizeof(dry));
                        inPeak = fmaxf(inPeak, ip); outPeak = fmaxf(outPeak, op);
                    }
                }
                cap->ReleaseBuffer(n);
            }
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) { Status(L"Stopped: a device was unplugged or changed"); break; }
            if (inPeak >= 0) { inLevel = Meter(inPeak); outLevel = Meter(outPeak); }
            // keep latency bounded (max ~60 ms queued)
            if (fifo.size() > 2880) fifo.erase(fifo.begin(), fifo.end() - 960);
            UINT32 pad = 0;
            if (FAILED(hr = cOut->GetCurrentPadding(&pad))) { if (hr == AUDCLNT_E_DEVICE_INVALIDATED) { Status(L"Stopped: output device changed"); break; } continue; }
            UINT32 room = outFrames - pad;
            UINT32 nw = (UINT32)fifo.size() < room ? (UINT32)fifo.size() : room;
            if (nw > 0) {
                BYTE* p = nullptr;
                if (SUCCEEDED(ren->GetBuffer(nw, &p))) {
                    memcpy(p, fifo.data(), nw * sizeof(float));
                    ren->ReleaseBuffer(nw, 0);
                    fifo.erase(fifo.begin(), fifo.begin() + nw);
                }
            }
        }
        if (cIn) cIn->Stop();
        if (cOut) cOut->Stop();
    done:
        SafeRelease(cap); SafeRelease(ren); SafeRelease(cIn); SafeRelease(cOut);
        SafeRelease(dIn); SafeRelease(dOut); SafeRelease(en);
        if (st) rnnoise_destroy(st);
        CloseHandle(evt);
        CoUninitialize();
        running = false; inLevel = 0; outLevel = 0;
    }
};

// ---------------------------------------------------------------- UI ids / globals
enum {
    IDC_TAB = 100,
    // output page
    IDC_OUT_COMBO, IDC_OUT_DEF, IDC_OUT_COMM, IDC_OUT_VOL, IDC_OUT_VOLTXT, IDC_OUT_MUTE, IDC_OUT_BAL, IDC_OUT_BALCTR,
    IDC_APP_LIST, IDC_APP_VOL, IDC_APP_VOLTXT, IDC_APP_MUTE, IDC_APP_ROUTE, IDC_APP_RESET,
    // input page
    IDC_IN_COMBO, IDC_IN_DEF, IDC_IN_COMM, IDC_IN_VOL, IDC_IN_VOLTXT, IDC_IN_MUTE,
    // noise page
    IDC_NR_MIC, IDC_NR_OUT, IDC_NR_ON, IDC_NR_STR, IDC_NR_STRTXT, IDC_NR_GATE, IDC_NR_GATETXT, IDC_NR_INLVL, IDC_NR_OUTLVL, IDC_NR_STATUS,
    IDC_NR_CABLE, IDC_NR_GETCABLE, IDC_NR_GUIDE, IDC_NR_USECABLE, IDC_NR_PRIVACY, IDC_NR_SOUNDSET, IDC_GUIDE_EDIT, IDC_GUIDE_CLOSE,
    // options page
    IDC_OPT_HOTKEYS, IDC_OPT_STARTUP, IDC_OPT_STARTMIN, IDC_OPT_HIDECLOSE, IDC_OPT_NRAUTO,
    // tray menu
    IDM_SHOW = 1000, IDM_MUTEOUT, IDM_MUTEIN, IDM_NR, IDM_EXIT, IDM_DEV0 = 1100
};
enum { HK_MICMUTE = 1, HK_OUTMUTE, HK_CYCLE, HK_VOLUP, HK_VOLDN, HK_NR };
#define WM_APP_TRAY   (WM_APP + 1)
#define WM_APP_DEVCHG (WM_APP + 3)
#define TIMER_POLL 1
#define TIMER_APPS 2

static HINSTANCE gInst;
static HWND gTab;
static std::vector<HWND> gPage[4];
static HFONT gFont;
static IMMDeviceEnumerator* gEnum = nullptr;
static std::vector<Dev> gRender, gCapture;
static std::wstring gDefOut, gDefIn, gSelOut, gSelIn;
static IAudioEndpointVolume *gOutVol = nullptr, *gInVol = nullptr;
struct Sess { DWORD pid; std::wstring name, key; ISimpleAudioVolume* vol; bool sys; };
static std::vector<Sess> gSess;
static std::wstring gSelSessKey;
static NoiseEngine gNR;
static NOTIFYICONDATAW gNid = {};
static UINT gTaskbarCreated;
static HWND gOsd = nullptr;
static std::wstring gOsdText;
static std::wstring gIni;
static bool gUpdating = false;

struct Settings {
    int hotkeys = 1, startMin = 0, hideClose = 1, nrAuto = 0, nrStrength = 100, nrGate = 0, guideShown = 0;
    std::wstring nrMic, nrOut;
} gSet;

static HWND Ctl(int id) { return GetDlgItem(gMain, id); }

// ---------------------------------------------------------------- settings
static int IniInt(const wchar_t* k, int def) { return GetPrivateProfileIntW(L"LiteMixer", k, def, gIni.c_str()); }
static std::wstring IniStr(const wchar_t* k) { wchar_t b[512]; GetPrivateProfileStringW(L"LiteMixer", k, L"", b, 512, gIni.c_str()); return b; }
static void IniPut(const wchar_t* k, const std::wstring& v) { WritePrivateProfileStringW(L"LiteMixer", k, v.c_str(), gIni.c_str()); }
static void IniPut(const wchar_t* k, int v) { IniPut(k, std::to_wstring(v)); }

static void LoadSettings() {
    wchar_t path[MAX_PATH];
    GetEnvironmentVariableW(L"APPDATA", path, MAX_PATH);
    std::wstring dir = std::wstring(path) + L"\\LiteMixer";
    CreateDirectoryW(dir.c_str(), nullptr);
    gIni = dir + L"\\LiteMixer.ini";
    gSet.hotkeys = IniInt(L"Hotkeys", 1); gSet.startMin = IniInt(L"StartMinimized", 0);
    gSet.hideClose = IniInt(L"HideOnClose", 1); gSet.nrAuto = IniInt(L"NoiseAuto", 0);
    gSet.nrStrength = IniInt(L"NoiseStrength", 100); gSet.nrGate = IniInt(L"NoiseGate", 0);
    gSet.guideShown = IniInt(L"GuideShown", 0);
    gSet.nrMic = IniStr(L"NoiseMic"); gSet.nrOut = IniStr(L"NoiseOut");
}
static void SaveSettings() {
    IniPut(L"Hotkeys", gSet.hotkeys); IniPut(L"StartMinimized", gSet.startMin);
    IniPut(L"HideOnClose", gSet.hideClose); IniPut(L"NoiseAuto", gSet.nrAuto);
    IniPut(L"NoiseStrength", gSet.nrStrength); IniPut(L"NoiseGate", gSet.nrGate);
    IniPut(L"GuideShown", gSet.guideShown);
    IniPut(L"NoiseMic", gSet.nrMic); IniPut(L"NoiseOut", gSet.nrOut);
}

static const wchar_t* RUNKEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static bool StartupEnabled() {
    HKEY k; bool r = false;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUNKEY, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        r = RegQueryValueExW(k, APP_NAME, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
        RegCloseKey(k);
    }
    return r;
}
static void SetStartup(bool on) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUNKEY, 0, KEY_WRITE, &k) != ERROR_SUCCESS) return;
    if (on) {
        wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring v = L"\"" + std::wstring(exe) + L"\" /tray";
        RegSetValueExW(k, APP_NAME, 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
    } else RegDeleteValueW(k, APP_NAME);
    RegCloseKey(k);
}

// ---------------------------------------------------------------- OSD popup
static void ShowOsd(const std::wstring& text) {
    gOsdText = text;
    HDC dc = GetDC(nullptr);
    HFONT f = CreateFontW(-S(20), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HGDIOBJ old = SelectObject(dc, f);
    SIZE sz; GetTextExtentPoint32W(dc, text.c_str(), (int)text.size(), &sz);
    SelectObject(dc, old); DeleteObject(f); ReleaseDC(nullptr, dc);
    int w = sz.cx + S(48), h = sz.cy + S(24);
    RECT wa; SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    SetWindowPos(gOsd, HWND_TOPMOST, (wa.left + wa.right - w) / 2, wa.bottom - h - S(80), w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(gOsd, nullptr, TRUE);
    SetTimer(gOsd, 1, 1300, nullptr);
}

static LRESULT CALLBACK OsdProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_PAINT) {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT r; GetClientRect(h, &r);
        HBRUSH b = CreateSolidBrush(RGB(32, 32, 32)); FillRect(dc, &r, b); DeleteObject(b);
        HFONT f = CreateFontW(-S(20), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HGDIOBJ old = SelectObject(dc, f);
        SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(240, 240, 240));
        DrawTextW(dc, gOsdText.c_str(), -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, old); DeleteObject(f);
        EndPaint(h, &ps); return 0;
    }
    if (m == WM_TIMER) { KillTimer(h, 1); ShowWindow(h, SW_HIDE); return 0; }
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    return DefWindowProcW(h, m, w, l);
}

// ---------------------------------------------------------------- device change notifications
class DevNotify : public IMMNotificationClient {
    LONG ref = 1;
    void Ping() { PostMessageW(gMain, WM_APP_DEVCHG, 0, 0); }
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&ref); if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** p) override {
        if (iid == IID_IUnknown || iid == IID_NotifyClient) { *p = this; AddRef(); return S_OK; }
        *p = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { Ping(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { Ping(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { Ping(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow, ERole, LPCWSTR) override { Ping(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
};
static DevNotify* gNotify = nullptr;

// ---------------------------------------------------------------- core logic
static IAudioEndpointVolume* OpenVol(const std::wstring& id) {
    IMMDevice* d = nullptr; IAudioEndpointVolume* v = nullptr;
    if (SUCCEEDED(gEnum->GetDevice(id.c_str(), &d))) {
        d->Activate(IID_EndpointVol, CLSCTX_ALL, nullptr, (void**)&v);
        d->Release();
    }
    return v;
}

static std::wstring NameOf(const std::vector<Dev>& v, const std::wstring& id) {
    for (auto& d : v) if (d.id == id) return d.name;
    return L"";
}

static void SetTrack(int id, int pos) {
    HWND h = Ctl(id);
    if (GetCapture() == h) return; // user is dragging
    SendMessageW(h, TBM_SETPOS, TRUE, pos);
}
static void SetPct(int id, int v) { SetWindowTextW(Ctl(id), (std::to_wstring(v) + L"%").c_str()); }
static void SetCheck(int id, bool on) { SendMessageW(Ctl(id), BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0); }
static bool GetCheck(int id) { return SendMessageW(Ctl(id), BM_GETCHECK, 0, 0) == BST_CHECKED; }

static void SyncOut() {
    bool has = gOutVol != nullptr;
    for (int id : {IDC_OUT_VOL, IDC_OUT_MUTE, IDC_OUT_BAL, IDC_OUT_BALCTR}) EnableWindow(Ctl(id), has);
    if (!has) return;
    float v = 0; BOOL m = FALSE; UINT ch = 0;
    gOutVol->GetMasterVolumeLevelScalar(&v); gOutVol->GetMute(&m); gOutVol->GetChannelCount(&ch);
    int pct = (int)lroundf(v * 100);
    SetTrack(IDC_OUT_VOL, pct); SetPct(IDC_OUT_VOLTXT, pct); SetCheck(IDC_OUT_MUTE, m);
    bool bal = ch >= 2;
    EnableWindow(Ctl(IDC_OUT_BAL), bal); EnableWindow(Ctl(IDC_OUT_BALCTR), bal);
    if (bal) {
        float L = 0, R = 0;
        gOutVol->GetChannelVolumeLevelScalar(0, &L); gOutVol->GetChannelVolumeLevelScalar(1, &R);
        int b = 0;
        if (L > R && L > 0) b = -(int)lroundf((1 - R / L) * 100);
        else if (R > L && R > 0) b = (int)lroundf((1 - L / R) * 100);
        SetTrack(IDC_OUT_BAL, b);
    }
}

static void SyncIn() {
    bool has = gInVol != nullptr;
    EnableWindow(Ctl(IDC_IN_VOL), has); EnableWindow(Ctl(IDC_IN_MUTE), has);
    if (!has) return;
    float v = 0; BOOL m = FALSE;
    gInVol->GetMasterVolumeLevelScalar(&v); gInVol->GetMute(&m);
    int pct = (int)lroundf(v * 100);
    SetTrack(IDC_IN_VOL, pct); SetPct(IDC_IN_VOLTXT, pct); SetCheck(IDC_IN_MUTE, m);
}

static void FillCombo(int id, const std::vector<Dev>& devs, const std::wstring& sel, const std::wstring& def, const wchar_t* first = nullptr) {
    HWND c = Ctl(id);
    SendMessageW(c, CB_RESETCONTENT, 0, 0);
    int selIdx = -1, base = 0;
    if (first) { SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)first); base = 1; if (sel.empty()) selIdx = 0; }
    for (size_t i = 0; i < devs.size(); i++) {
        std::wstring t = devs[i].name;
        if (devs[i].id == def) t += L"   (default)";
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)t.c_str());
        if (devs[i].id == sel) selIdx = (int)i + base;
    }
    SendMessageW(c, CB_SETCURSEL, selIdx, 0);
}

static void RefreshSessions(bool force);

static void BindOut(const std::wstring& id) {
    gSelOut = id; SafeRelease(gOutVol);
    if (!id.empty()) gOutVol = OpenVol(id);
    SyncOut();
    gSelSessKey.clear();
    RefreshSessions(true);
}
static void BindIn(const std::wstring& id) {
    gSelIn = id; SafeRelease(gInVol);
    if (!id.empty()) gInVol = OpenVol(id);
    SyncIn();
}

static void UpdateTrayTip();

// ---------------------------------------------------------------- VB CABLE helpers and setup guide
static const wchar_t* kCableUrl = L"https://vb-audio.com/Cable/";
static HWND gGuide = nullptr;

static std::wstring FindDev(const std::vector<Dev>& v, const wchar_t* part) {
    for (auto& d : v) if (d.name.find(part) != std::wstring::npos) return d.id;
    return L"";
}
static bool CableInstalled() { return !FindDev(gRender, L"CABLE Input").empty(); }

static void OpenUrl(const wchar_t* url) { ShellExecuteW(gMain, L"open", url, nullptr, nullptr, SW_SHOWNORMAL); }

static void UpdateCableUI() {
    bool ok = CableInstalled();
    bool using_ = ok && gSet.nrOut == FindDev(gRender, L"CABLE Input");
    const wchar_t* t = !ok ? L"VB CABLE: not installed yet. Click Download VB CABLE, then follow the Setup guide."
                     : using_ ? L"VB CABLE: installed and in use. In Teams / Zoom / Webex pick \"CABLE Output\" as your mic."
                              : L"VB CABLE: installed. Click Send to CABLE Input to use it in other apps.";
    SetWindowTextW(GetDlgItem(gMain, IDC_NR_CABLE), t);
    EnableWindow(GetDlgItem(gMain, IDC_NR_USECABLE), ok && !using_);
}

static const wchar_t* kGuideText =
L"AI NOISE REDUCTION SETUP\r\n"
L"LiteMixer cleans your microphone with RNNoise, a small neural network trained on speech. It removes keyboard clicks, fans, AC hum, hiss and room noise while keeping your voice.\r\n"
L"\r\n"
L"Windows does not let a normal program create a new microphone. So LiteMixer sends the cleaned audio into a free virtual audio cable called VB CABLE, and your meeting and calling apps use that cable as their mic.\r\n"
L"\r\n"
L"==============================\r\n"
L"STEP 1   Install VB CABLE (one time only)\r\n"
L"==============================\r\n"
L"1. Click the Download VB CABLE button below. The VB Audio page opens in your browser.\r\n"
L"2. Under \"Download and Install VB CABLE Driver\", click the New Package zip (VBCABLE_Driver_Pack45.zip or newer).\r\n"
L"3. Right click the downloaded zip and choose Extract All.\r\n"
L"4. Open the extracted folder, right click VBCABLE_Setup_x64.exe and choose Run as administrator.\r\n"
L"   (This driver install is the ONLY step that needs admin. LiteMixer itself never does.)\r\n"
L"5. Click Install Driver and wait for the confirmation.\r\n"
L"6. Restart your PC.\r\n"
L"\r\n"
L"After the restart, the AI Noise Reduction tab will say \"VB CABLE: installed\".\r\n"
L"You will have a new speaker called CABLE Input and a new microphone called CABLE Output.\r\n"
L"\r\n"
L"==============================\r\n"
L"STEP 2   Hear it on your headset first\r\n"
L"==============================\r\n"
L"1. Go to the AI Noise Reduction tab.\r\n"
L"2. Microphone to clean: pick your real microphone.\r\n"
L"3. Send cleaned audio to: pick your headset.\r\n"
L"4. Tick Enable AI noise reduction and talk.\r\n"
L"5. Watch the meters. When you stop talking, Mic in still shows room noise but Clean out should drop almost to nothing.\r\n"
L"\r\n"
L"==============================\r\n"
L"STEP 3   Use it in Teams, Zoom, Webex and other apps\r\n"
L"==============================\r\n"
L"1. Click Send to CABLE Input (or pick CABLE Input in the Send cleaned audio to list).\r\n"
L"2. In your app, choose CABLE Output as the microphone:\r\n"
L"   Microsoft Teams: Settings > Devices > Microphone > CABLE Output.\r\n"
L"   Zoom: Settings > Audio > Microphone > CABLE Output.\r\n"
L"   Webex: Settings > Audio > Microphone > CABLE Output.\r\n"
L"   Google Meet: Settings > Audio > Microphone > CABLE Output.\r\n"
L"   Softphones, dictation and recording software: pick CABLE Output as the input device.\r\n"
L"   Turn off the app's own noise suppression (or set it to Low) so your voice is not cleaned twice.\r\n"
L"   Want every app to use it? On the Microphone tab, select CABLE Output and click Set as default.\r\n"
L"\r\n"
L"IMPORTANT: never make CABLE Input your default speaker. If you do, your call audio and system sounds get sent into your mic.\r\n"
L"\r\n"
L"==============================\r\n"
L"STEP 4   Keep it running (optional)\r\n"
L"==============================\r\n"
L"On the Hotkeys & Options tab, tick:\r\n"
L"   Start with Windows (in tray)\r\n"
L"   Turn on AI noise reduction when LiteMixer starts\r\n"
L"Ctrl+Alt+N turns noise reduction on or off from anywhere.\r\n"
L"\r\n"
L"==============================\r\n"
L"TUNING\r\n"
L"==============================\r\n"
L"Strength: 100% is full cleaning. Lower it if your voice sounds watery or robotic.\r\n"
L"Voice gate: silences the gaps between words. Try 40 to 60 if clicks still get through. Turn it down if the ends of your words get cut off.\r\n"
L"\r\n"
L"==============================\r\n"
L"TROUBLESHOOTING\r\n"
L"==============================\r\n"
L"Status says Error starting mic: click Mic privacy settings and turn on \"Let desktop apps access your microphone\".\r\n"
L"Nobody can hear you: check your app uses CABLE Output, and that the Clean out meter moves when you talk.\r\n"
L"VB CABLE still not detected: make sure you restarted after installing, then reopen LiteMixer.\r\n"
L"Audio crackles: open Windows sound settings, and set both CABLE devices and your mic to 48000 Hz.\r\n";

static LRESULT CALLBACK GuideProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE: {
        auto mk = [&](const wchar_t* cls, const wchar_t* txt, DWORD st, int x, int y, int cw, int ch, int id, DWORD ex = 0) {
            HWND c = CreateWindowExW(ex, cls, txt, WS_CHILD | WS_VISIBLE | st, S(x), S(y), S(cw), S(ch), h, (HMENU)(INT_PTR)id, gInst, nullptr);
            SendMessageW(c, WM_SETFONT, (WPARAM)gFont, FALSE);
            return c;
        };
        mk(L"EDIT", kGuideText, ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL, 10, 10, 580, 440, IDC_GUIDE_EDIT, WS_EX_CLIENTEDGE);
        mk(L"BUTTON", L"Download VB CABLE", BS_PUSHBUTTON, 10, 460, 150, 28, IDC_NR_GETCABLE);
        mk(L"BUTTON", L"Mic privacy settings", BS_PUSHBUTTON, 168, 460, 150, 28, IDC_NR_PRIVACY);
        mk(L"BUTTON", L"Close", BS_DEFPUSHBUTTON, 490, 460, 100, 28, IDC_GUIDE_CLOSE);
        return 0;
    }
    case WM_CTLCOLORSTATIC: // read only edit: keep it white and easy to read
        SetBkColor((HDC)w, GetSysColor(COLOR_WINDOW));
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDC_NR_GETCABLE: OpenUrl(kCableUrl); break;
        case IDC_NR_PRIVACY: OpenUrl(L"ms-settings:privacy-microphone"); break;
        case IDC_GUIDE_CLOSE: DestroyWindow(h); break;
        }
        return 0;
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_DESTROY: gGuide = nullptr; return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static void ShowGuide() {
    if (gGuide) { ShowWindow(gGuide, SW_SHOWNORMAL); SetForegroundWindow(gGuide); return; }
    RECT r = {0, 0, S(600), S(498)};
    DWORD st = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    AdjustWindowRect(&r, st, FALSE);
    RECT mr; GetWindowRect(gMain, &mr);
    gGuide = CreateWindowExW(0, L"LiteMixerGuide", L"LiteMixer: AI noise reduction setup guide", st,
                             mr.left + S(30), mr.top + S(30), r.right - r.left, r.bottom - r.top, gMain, nullptr, gInst, nullptr);
    ShowWindow(gGuide, SW_SHOWNORMAL);
    SendDlgItemMessageW(gGuide, IDC_GUIDE_EDIT, EM_SETSEL, 0, 0);
}

static void RefreshDevices() {
    gUpdating = true;
    gRender = ListDevices(gEnum, eRender);
    gCapture = ListDevices(gEnum, eCapture);
    gDefOut = DefaultId(gEnum, eRender, eConsole);
    gDefIn = DefaultId(gEnum, eCapture, eConsole);
    auto exists = [](const std::vector<Dev>& v, const std::wstring& id) { for (auto& d : v) if (d.id == id) return true; return false; };
    std::wstring out = exists(gRender, gSelOut) ? gSelOut : gDefOut;
    std::wstring in = exists(gCapture, gSelIn) ? gSelIn : gDefIn;
    FillCombo(IDC_OUT_COMBO, gRender, out, gDefOut);
    FillCombo(IDC_IN_COMBO, gCapture, in, gDefIn);
    // noise reduction pickers
    if (!exists(gCapture, gSet.nrMic)) gSet.nrMic = gDefIn;
    if (!exists(gRender, gSet.nrOut)) {
        gSet.nrOut.clear();
        for (auto& d : gRender) if (d.name.find(L"CABLE Input") != std::wstring::npos) { gSet.nrOut = d.id; break; }
        if (gSet.nrOut.empty()) gSet.nrOut = gDefOut;
    }
    FillCombo(IDC_NR_MIC, gCapture, gSet.nrMic, gDefIn);
    FillCombo(IDC_NR_OUT, gRender, gSet.nrOut, gDefOut);
    UpdateCableUI();
    gUpdating = false;
    if (out != gSelOut || !gOutVol) BindOut(out); else { SyncOut(); RefreshSessions(true); }
    if (in != gSelIn || !gInVol) BindIn(in); else SyncIn();
    UpdateTrayTip();
}

static void ReleaseSessions() { for (auto& s : gSess) SafeRelease(s.vol); gSess.clear(); }

static void SyncAppControls() {
    Sess* s = nullptr;
    for (auto& x : gSess) if (x.key == gSelSessKey) s = &x;
    for (int id : {IDC_APP_VOL, IDC_APP_MUTE, IDC_APP_ROUTE}) EnableWindow(Ctl(id), s != nullptr);
    if (!s) { SetWindowTextW(Ctl(IDC_APP_VOLTXT), L""); return; }
    float v = 0; BOOL m = FALSE;
    s->vol->GetMasterVolume(&v); s->vol->GetMute(&m);
    int pct = (int)lroundf(v * 100);
    SetTrack(IDC_APP_VOL, pct); SetPct(IDC_APP_VOLTXT, pct); SetCheck(IDC_APP_MUTE, m);
    if (GetFocus() != Ctl(IDC_APP_ROUTE)) {
        gUpdating = true;
        std::wstring r = s->sys ? L"" : AppRoute(s->pid), selId;
        for (auto& d : gRender) if (!r.empty() && r.find(d.id) != std::wstring::npos) selId = d.id;
        FillCombo(IDC_APP_ROUTE, gRender, selId, gDefOut, L"Follow Windows default");
        EnableWindow(Ctl(IDC_APP_ROUTE), !s->sys && RouteFactory() != nullptr);
        gUpdating = false;
    }
}

static void RefreshSessions(bool force) {
    std::vector<Sess> fresh;
    IMMDevice* d = nullptr; IAudioSessionManager2* mgr = nullptr; IAudioSessionEnumerator* se = nullptr;
    if (!gSelOut.empty() && SUCCEEDED(gEnum->GetDevice(gSelOut.c_str(), &d)) &&
        SUCCEEDED(d->Activate(IID_SessMgr2, CLSCTX_ALL, nullptr, (void**)&mgr)) &&
        SUCCEEDED(mgr->GetSessionEnumerator(&se))) {
        int n = 0; se->GetCount(&n);
        for (int i = 0; i < n; i++) {
            IAudioSessionControl* c = nullptr; IAudioSessionControl2* c2 = nullptr;
            if (FAILED(se->GetSession(i, &c))) continue;
            AudioSessionState stt;
            if (SUCCEEDED(c->GetState(&stt)) && stt != AudioSessionStateExpired &&
                SUCCEEDED(c->QueryInterface(IID_SessCtl2, (void**)&c2))) {
                Sess s{}; c2->GetProcessId(&s.pid);
                s.sys = c2->IsSystemSoundsSession() == S_OK;
                s.name = s.sys ? L"System sounds" : ProcName(s.pid);
                LPWSTR inst = nullptr;
                if (SUCCEEDED(c2->GetSessionInstanceIdentifier(&inst))) { s.key = inst; CoTaskMemFree(inst); }
                if (SUCCEEDED(c->QueryInterface(IID_SimpleVol, (void**)&s.vol))) fresh.push_back(s);
                c2->Release();
            }
            c->Release();
        }
    }
    SafeRelease(se); SafeRelease(mgr); SafeRelease(d);

    bool same = !force && fresh.size() == gSess.size();
    if (same) for (size_t i = 0; i < fresh.size(); i++) if (fresh[i].key != gSess[i].key) { same = false; break; }
    ReleaseSessions();
    gSess = fresh;

    HWND lv = Ctl(IDC_APP_LIST);
    if (!same) {
        SendMessageW(lv, WM_SETREDRAW, FALSE, 0);
        ListView_DeleteAllItems(lv);
        for (size_t i = 0; i < gSess.size(); i++) {
            LVITEMW it = {}; it.mask = LVIF_TEXT; it.iItem = (int)i;
            it.pszText = (LPWSTR)gSess[i].name.c_str();
            ListView_InsertItem(lv, &it);
        }
    }
    gUpdating = true;
    for (size_t i = 0; i < gSess.size(); i++) {
        float v = 0; BOOL m = FALSE;
        gSess[i].vol->GetMasterVolume(&v); gSess[i].vol->GetMute(&m);
        std::wstring vs = std::to_wstring((int)lroundf(v * 100)) + L"%";
        ListView_SetItemText(lv, (int)i, 1, (LPWSTR)vs.c_str());
        ListView_SetItemText(lv, (int)i, 2, (LPWSTR)(m ? L"Muted" : L""));
        if (!same && gSess[i].key == gSelSessKey) ListView_SetItemState(lv, (int)i, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    }
    gUpdating = false;
    if (!same) SendMessageW(lv, WM_SETREDRAW, TRUE, 0);
    bool found = false; for (auto& s : gSess) if (s.key == gSelSessKey) found = true;
    if (!found) gSelSessKey.clear();
    SyncAppControls();
}

static void ToggleMute(IAudioEndpointVolume* v, const wchar_t* what) {
    if (!v) return;
    BOOL m = FALSE; v->GetMute(&m); v->SetMute(!m, nullptr);
    ShowOsd(std::wstring(what) + (m ? L" on" : L" muted"));
}

static void NudgeDefaultVolume(float delta) {
    IAudioEndpointVolume* v = OpenVol(gDefOut);
    if (!v) return;
    float cur = 0; v->GetMasterVolumeLevelScalar(&cur);
    float nv = fminf(1.0f, fmaxf(0.0f, cur + delta));
    v->SetMasterVolumeLevelScalar(nv, nullptr);
    if (nv > 0) v->SetMute(FALSE, nullptr);
    v->Release();
    ShowOsd(L"Volume " + std::to_wstring((int)lroundf(nv * 100)) + L"%");
}

static void CycleOutput() {
    if (gRender.empty()) return;
    size_t i = 0;
    for (; i < gRender.size(); i++) if (gRender[i].id == gDefOut) break;
    size_t next = (i + 1) % gRender.size();
    if (SetDefaultDevice(gRender[next].id, false)) ShowOsd(L"Output: " + gRender[next].name);
}

static void NrApplyUI() {
    SetCheck(IDC_NR_ON, gNR.running.load());
}
static void NrStart() {
    if (gSet.nrMic.empty() || gSet.nrOut.empty()) { SetWindowTextW(Ctl(IDC_NR_STATUS), L"Pick a microphone and an output first"); return; }
    gNR.strength = gSet.nrStrength / 100.0f;
    gNR.gate = gSet.nrGate / 100.0f;
    gNR.Start(gSet.nrMic, gSet.nrOut);
    SetWindowTextW(Ctl(IDC_NR_STATUS), L"Starting...");
    NrApplyUI();
}
static void NrStop() { gNR.Stop(); SetWindowTextW(Ctl(IDC_NR_STATUS), L"Off"); NrApplyUI(); }
static void NrToggle(bool osd) {
    if (gNR.running) NrStop(); else NrStart();
    if (osd) ShowOsd(gNR.running ? L"Noise reduction on" : L"Noise reduction off");
}

static void RegisterHotkeys(bool on) {
    for (int i = HK_MICMUTE; i <= HK_NR; i++) UnregisterHotKey(gMain, i);
    if (!on) return;
    const UINT mod = MOD_CONTROL | MOD_ALT;
    RegisterHotKey(gMain, HK_MICMUTE, mod | MOD_NOREPEAT, 'M');
    RegisterHotKey(gMain, HK_OUTMUTE, mod | MOD_NOREPEAT, 'S');
    RegisterHotKey(gMain, HK_CYCLE, mod | MOD_NOREPEAT, 'D');
    RegisterHotKey(gMain, HK_VOLUP, mod, VK_UP);
    RegisterHotKey(gMain, HK_VOLDN, mod, VK_DOWN);
    RegisterHotKey(gMain, HK_NR, mod | MOD_NOREPEAT, 'N');
}

// ---------------------------------------------------------------- tray
static void UpdateTrayTip() {
    std::wstring t = L"LiteMixer\nOutput: " + NameOf(gRender, gDefOut);
    if (gNR.running) t += L"\nNoise reduction on";
    wcsncpy(gNid.szTip, t.c_str(), 127); gNid.szTip[127] = 0;
    gNid.uFlags = NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &gNid);
}
static void AddTray() {
    gNid.cbSize = sizeof(gNid); gNid.hWnd = gMain; gNid.uID = 1;
    gNid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    gNid.uCallbackMessage = WM_APP_TRAY;
    gNid.hIcon = (HICON)LoadImageW(gInst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    wcscpy(gNid.szTip, L"LiteMixer");
    Shell_NotifyIconW(NIM_ADD, &gNid);
}
static void ShowMain() { ShowWindow(gMain, SW_SHOWNORMAL); SetForegroundWindow(gMain); RefreshDevices(); }

static void TrayMenu() {
    HMENU m = CreatePopupMenu(), dm = CreatePopupMenu();
    for (size_t i = 0; i < gRender.size() && i < 90; i++)
        AppendMenuW(dm, MF_STRING | (gRender[i].id == gDefOut ? MF_CHECKED : 0), IDM_DEV0 + i, gRender[i].name.c_str());
    BOOL mo = FALSE, mi = FALSE;
    if (IAudioEndpointVolume* v = OpenVol(gDefOut)) { v->GetMute(&mo); v->Release(); }
    if (IAudioEndpointVolume* v = OpenVol(gDefIn)) { v->GetMute(&mi); v->Release(); }
    AppendMenuW(m, MF_STRING, IDM_SHOW, L"Open LiteMixer");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)dm, L"Output device");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (mo ? MF_CHECKED : 0), IDM_MUTEOUT, L"Mute speakers / headset");
    AppendMenuW(m, MF_STRING | (mi ? MF_CHECKED : 0), IDM_MUTEIN, L"Mute microphone");
    AppendMenuW(m, MF_STRING | (gNR.running ? MF_CHECKED : 0), IDM_NR, L"AI noise reduction");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"Exit");
    SetMenuDefaultItem(m, IDM_SHOW, FALSE);
    POINT p; GetCursorPos(&p);
    SetForegroundWindow(gMain);
    TrackPopupMenu(m, TPM_RIGHTBUTTON, p.x, p.y, 0, gMain, nullptr);
    PostMessageW(gMain, WM_NULL, 0, 0);
    DestroyMenu(m);
}

// ---------------------------------------------------------------- UI construction
static HWND Mk(int page, const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id, DWORD ex = 0) {
    HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | style, S(x), S(y), S(w), S(h), gMain, (HMENU)(INT_PTR)id, gInst, nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)gFont, FALSE);
    if (page >= 0) gPage[page].push_back(c); else ShowWindow(c, SW_SHOW);
    return c;
}
static HWND Label(int p, const wchar_t* t, int x, int y, int w, int h = 18, int id = -1) { return Mk(p, L"STATIC", t, 0, x, y, w, h, id); }
static HWND Button(int p, const wchar_t* t, int x, int y, int w, int id) { return Mk(p, L"BUTTON", t, BS_PUSHBUTTON | WS_TABSTOP, x, y, w, 26, id); }
static HWND Check(int p, const wchar_t* t, int x, int y, int w, int id) { return Mk(p, L"BUTTON", t, BS_AUTOCHECKBOX | WS_TABSTOP, x, y, w, 20, id); }
static HWND Combo(int p, int x, int y, int w, int id) { return Mk(p, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, x, y, w, 300, id); }
static HWND Track(int p, int x, int y, int w, int id, int lo, int hi) {
    HWND t = Mk(p, TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_NOTICKS | WS_TABSTOP, x, y, w, 30, id);
    SendMessageW(t, TBM_SETRANGE, TRUE, MAKELPARAM(lo, hi));
    SendMessageW(t, TBM_SETPAGESIZE, 0, 5);
    return t;
}

static void ShowPage(int p) {
    for (int i = 0; i < 4; i++) for (HWND h : gPage[i]) ShowWindow(h, i == p ? SW_SHOW : SW_HIDE);
}

static void BuildUI() {
    gTab = Mk(-1, WC_TABCONTROLW, L"", TCS_BUTTONS | TCS_FLATBUTTONS | TCS_FIXEDWIDTH | WS_TABSTOP, 12, 10, 476, 28, IDC_TAB);
    SendMessageW(gTab, TCM_SETITEMSIZE, 0, MAKELPARAM(S(114), S(26)));
    const wchar_t* names[] = {L"Speakers / Headset", L"Microphone", L"AI Noise Reduction", L"Hotkeys && Options"};
    for (int i = 0; i < 4; i++) { TCITEMW ti = {}; ti.mask = TCIF_TEXT; ti.pszText = (LPWSTR)names[i]; TabCtrl_InsertItem(gTab, i, &ti); }

    // page 0: output
    Label(0, L"Playback device:", 12, 50, 200);
    Combo(0, 12, 70, 476, IDC_OUT_COMBO);
    Button(0, L"Set as default", 12, 102, 150, IDC_OUT_DEF);
    Button(0, L"Set as default for calls", 170, 102, 180, IDC_OUT_COMM);
    Label(0, L"Volume", 12, 144, 60);
    Track(0, 70, 138, 360, IDC_OUT_VOL, 0, 100);
    Label(0, L"", 436, 144, 52, 18, IDC_OUT_VOLTXT);
    Check(0, L"Mute", 12, 174, 120, IDC_OUT_MUTE);
    Label(0, L"Balance", 12, 206, 60);
    Track(0, 70, 200, 360, IDC_OUT_BAL, -100, 100);
    Button(0, L"Center", 436, 202, 52, IDC_OUT_BALCTR);
    Mk(0, L"BUTTON", L"Apps on this device", BS_GROUPBOX, 12, 240, 476, 236, -1);
    HWND lv = Mk(0, WC_LISTVIEWW, L"", LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_NOSORTHEADER | WS_TABSTOP, 22, 262, 456, 112, IDC_APP_LIST, WS_EX_CLIENTEDGE);
    ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    LVCOLUMNW col = {}; col.mask = LVCF_TEXT | LVCF_WIDTH;
    col.pszText = (LPWSTR)L"App"; col.cx = S(280); ListView_InsertColumn(lv, 0, &col);
    col.pszText = (LPWSTR)L"Volume"; col.cx = S(70); ListView_InsertColumn(lv, 1, &col);
    col.pszText = (LPWSTR)L"Mute"; col.cx = S(80); ListView_InsertColumn(lv, 2, &col);
    Label(0, L"App volume", 22, 390, 76);
    Track(0, 100, 384, 300, IDC_APP_VOL, 0, 100);
    Label(0, L"", 406, 390, 60, 18, IDC_APP_VOLTXT);
    Check(0, L"Mute app", 22, 416, 100, IDC_APP_MUTE);
    Label(0, L"Send app to:", 22, 446, 76);
    Combo(0, 100, 442, 270, IDC_APP_ROUTE);
    Button(0, L"Reset all apps", 376, 441, 102, IDC_APP_RESET);

    // page 1: microphone
    Label(1, L"Recording device:", 12, 50, 200);
    Combo(1, 12, 70, 476, IDC_IN_COMBO);
    Button(1, L"Set as default", 12, 102, 150, IDC_IN_DEF);
    Button(1, L"Set as default for calls", 170, 102, 180, IDC_IN_COMM);
    Label(1, L"Volume", 12, 144, 60);
    Track(1, 70, 138, 360, IDC_IN_VOL, 0, 100);
    Label(1, L"", 436, 144, 52, 18, IDC_IN_VOLTXT);
    Check(1, L"Mute", 12, 174, 120, IDC_IN_MUTE);
    Label(1, L"Tip: Ctrl+Alt+M mutes or unmutes your default microphone from anywhere,\nwith an on screen popup so you always know the state.", 12, 214, 476, 40);

    // page 2: noise reduction
    Label(2, L"Microphone to clean:", 12, 50, 200);
    Combo(2, 12, 70, 476, IDC_NR_MIC);
    Label(2, L"Send cleaned audio to:", 12, 104, 200);
    Combo(2, 12, 124, 476, IDC_NR_OUT);
    Check(2, L"Enable AI noise reduction  (Ctrl+Alt+N)", 12, 160, 300, IDC_NR_ON);
    Label(2, L"Strength", 12, 198, 80);
    Track(2, 100, 192, 330, IDC_NR_STR, 0, 100);
    Label(2, L"", 436, 198, 52, 18, IDC_NR_STRTXT);
    Label(2, L"Voice gate", 12, 236, 80);
    Track(2, 100, 230, 330, IDC_NR_GATE, 0, 95);
    Label(2, L"", 436, 236, 52, 18, IDC_NR_GATETXT);
    Label(2, L"Mic in", 12, 274, 80);
    Mk(2, PROGRESS_CLASSW, L"", PBS_SMOOTH, 100, 276, 330, 14, IDC_NR_INLVL);
    Label(2, L"Clean out", 12, 298, 80);
    Mk(2, PROGRESS_CLASSW, L"", PBS_SMOOTH, 100, 300, 330, 14, IDC_NR_OUTLVL);
    Label(2, L"Off", 12, 326, 476, 18, IDC_NR_STATUS);
    Mk(2, L"BUTTON", L"VB CABLE (lets Teams, Zoom, Webex use the clean audio)", BS_GROUPBOX, 12, 348, 476, 132, -1);
    Label(2, L"", 22, 368, 456, 34, IDC_NR_CABLE);
    Button(2, L"Download VB CABLE", 22, 404, 146, IDC_NR_GETCABLE);
    Button(2, L"Setup guide", 176, 404, 146, IDC_NR_GUIDE);
    Button(2, L"Send to CABLE Input", 330, 404, 148, IDC_NR_USECABLE);
    Button(2, L"Mic privacy settings", 22, 440, 146, IDC_NR_PRIVACY);
    Button(2, L"Windows sound settings", 176, 440, 146, IDC_NR_SOUNDSET);

    // page 3: options
    Mk(3, L"BUTTON", L"Global hotkeys", BS_GROUPBOX, 12, 48, 476, 172, -1);
    Check(3, L"Enable global hotkeys", 24, 70, 300, IDC_OPT_HOTKEYS);
    Label(3, L"Ctrl+Alt+M\nCtrl+Alt+S\nCtrl+Alt+D\nCtrl+Alt+Up / Down\nCtrl+Alt+N", 40, 96, 140, 116);
    Label(3, L"Mute / unmute microphone\n"
             L"Mute / unmute speakers or headset\n"
             L"Switch to next output device\n"
             L"Volume up / down\n"
             L"AI noise reduction on / off", 190, 96, 290, 116);
    Check(3, L"Start with Windows (in tray)", 12, 236, 300, IDC_OPT_STARTUP);
    Check(3, L"Start minimized to tray", 12, 262, 300, IDC_OPT_STARTMIN);
    Check(3, L"Close button hides to tray", 12, 288, 300, IDC_OPT_HIDECLOSE);
    Check(3, L"Turn on AI noise reduction when LiteMixer starts", 12, 314, 400, IDC_OPT_NRAUTO);
    Label(3, L"LiteMixer " APP_VER L"   Portable, no admin rights needed.\n"
             L"Noise reduction powered by RNNoise (Xiph.Org, BSD license).\n"
             L"Settings: %APPDATA%\\LiteMixer\\LiteMixer.ini", 12, 360, 476, 60);

    SetWindowPos(gTab, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);

    SetCheck(IDC_OPT_HOTKEYS, gSet.hotkeys); SetCheck(IDC_OPT_STARTUP, StartupEnabled());
    SetCheck(IDC_OPT_STARTMIN, gSet.startMin); SetCheck(IDC_OPT_HIDECLOSE, gSet.hideClose);
    SetCheck(IDC_OPT_NRAUTO, gSet.nrAuto);
    SendMessageW(Ctl(IDC_NR_STR), TBM_SETPOS, TRUE, gSet.nrStrength); SetPct(IDC_NR_STRTXT, gSet.nrStrength);
    SendMessageW(Ctl(IDC_NR_GATE), TBM_SETPOS, TRUE, gSet.nrGate);
    SetWindowTextW(Ctl(IDC_NR_GATETXT), gSet.nrGate ? std::to_wstring(gSet.nrGate).c_str() : L"Off");
    ShowPage(0);
}

static int ComboDev(int id, const std::vector<Dev>& v, std::wstring& outId, int base = 0) {
    int i = (int)SendMessageW(Ctl(id), CB_GETCURSEL, 0, 0) - base;
    if (i >= 0 && i < (int)v.size()) { outId = v[i].id; return i; }
    outId.clear(); return -1;
}

// ---------------------------------------------------------------- window proc
static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == gTaskbarCreated && m) { AddTray(); UpdateTrayTip(); return 0; }
    switch (m) {
    case WM_CREATE:
        gMain = h;
        BuildUI();
        AddTray();
        RegisterHotkeys(gSet.hotkeys);
        SetTimer(h, TIMER_POLL, 120, nullptr);
        SetTimer(h, TIMER_APPS, 1500, nullptr);
        return 0;
    case WM_NOTIFY: {
        NMHDR* nh = (NMHDR*)l;
        if (nh->idFrom == IDC_TAB && nh->code == TCN_SELCHANGE) {
            int pg = TabCtrl_GetCurSel(gTab);
            ShowPage(pg);
            if (pg == 2 && !gSet.guideShown && !CableInstalled()) { gSet.guideShown = 1; SaveSettings(); ShowGuide(); }
        }
        if (nh->idFrom == IDC_APP_LIST && nh->code == LVN_ITEMCHANGED && !gUpdating) {
            NMLISTVIEW* nl = (NMLISTVIEW*)l;
            if ((nl->uNewState & LVIS_SELECTED) && nl->iItem >= 0 && nl->iItem < (int)gSess.size()) {
                gSelSessKey = gSess[nl->iItem].key; SyncAppControls();
            }
        }
        return 0;
    }
    case WM_HSCROLL: {
        HWND t = (HWND)l; int id = GetDlgCtrlID(t);
        int pos = (int)SendMessageW(t, TBM_GETPOS, 0, 0);
        if (id == IDC_OUT_VOL && gOutVol) { gOutVol->SetMasterVolumeLevelScalar(pos / 100.0f, nullptr); SetPct(IDC_OUT_VOLTXT, pos); }
        else if (id == IDC_IN_VOL && gInVol) { gInVol->SetMasterVolumeLevelScalar(pos / 100.0f, nullptr); SetPct(IDC_IN_VOLTXT, pos); }
        else if (id == IDC_OUT_BAL && gOutVol) {
            float mv = 0; gOutVol->GetMasterVolumeLevelScalar(&mv);
            float L = pos > 0 ? 1 - pos / 100.0f : 1, R = pos < 0 ? 1 + pos / 100.0f : 1;
            gOutVol->SetChannelVolumeLevelScalar(0, mv * L, nullptr);
            gOutVol->SetChannelVolumeLevelScalar(1, mv * R, nullptr);
        }
        else if (id == IDC_APP_VOL) {
            for (auto& s : gSess) if (s.key == gSelSessKey) s.vol->SetMasterVolume(pos / 100.0f, nullptr);
            SetPct(IDC_APP_VOLTXT, pos);
        }
        else if (id == IDC_NR_STR) { gSet.nrStrength = pos; gNR.strength = pos / 100.0f; SetPct(IDC_NR_STRTXT, pos); }
        else if (id == IDC_NR_GATE) {
            gSet.nrGate = pos; gNR.gate = pos / 100.0f;
            SetWindowTextW(Ctl(IDC_NR_GATETXT), pos ? std::to_wstring(pos).c_str() : L"Off");
        }
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(w), code = HIWORD(w);
        if (code == CBN_SELCHANGE && !gUpdating) {
            std::wstring dev;
            if (id == IDC_OUT_COMBO) { ComboDev(id, gRender, dev); BindOut(dev); }
            else if (id == IDC_IN_COMBO) { ComboDev(id, gCapture, dev); BindIn(dev); }
            else if (id == IDC_NR_MIC || id == IDC_NR_OUT) {
                ComboDev(IDC_NR_MIC, gCapture, gSet.nrMic); ComboDev(IDC_NR_OUT, gRender, gSet.nrOut);
                UpdateCableUI();
                if (gNR.running) NrStart();
            }
            else if (id == IDC_APP_ROUTE) {
                ComboDev(id, gRender, dev, 1);
                for (auto& s : gSess) if (s.key == gSelSessKey) {
                    if (!RouteApp(s.pid, dev)) MessageBoxW(h, L"Windows refused the per app routing request.\nThis needs Windows 10 (April 2018 update) or newer.", APP_NAME, MB_ICONWARNING);
                }
                SetFocus(Ctl(IDC_APP_LIST));
                SetTimer(h, TIMER_APPS, 400, nullptr);
            }
            return 0;
        }
        switch (id) {
        case IDC_OUT_DEF: case IDC_OUT_COMM: SetDefaultDevice(gSelOut, id == IDC_OUT_COMM); RefreshDevices(); break;
        case IDC_IN_DEF: case IDC_IN_COMM: SetDefaultDevice(gSelIn, id == IDC_IN_COMM); RefreshDevices(); break;
        case IDC_OUT_MUTE: if (gOutVol) gOutVol->SetMute(GetCheck(id), nullptr); break;
        case IDC_IN_MUTE: if (gInVol) gInVol->SetMute(GetCheck(id), nullptr); break;
        case IDC_OUT_BALCTR:
            if (gOutVol) { float mv = 0; gOutVol->GetMasterVolumeLevelScalar(&mv);
                gOutVol->SetChannelVolumeLevelScalar(0, mv, nullptr); gOutVol->SetChannelVolumeLevelScalar(1, mv, nullptr);
                SendMessageW(Ctl(IDC_OUT_BAL), TBM_SETPOS, TRUE, 0); }
            break;
        case IDC_APP_MUTE: for (auto& s : gSess) if (s.key == gSelSessKey) s.vol->SetMute(GetCheck(id), nullptr); break;
        case IDC_APP_RESET:
            if (!ClearAllRoutes()) MessageBoxW(h, L"Per app routing is not available on this version of Windows.", APP_NAME, MB_ICONWARNING);
            RefreshSessions(true); break;
        case IDC_NR_GETCABLE: OpenUrl(kCableUrl); break;
        case IDC_NR_GUIDE: ShowGuide(); break;
        case IDC_NR_PRIVACY: OpenUrl(L"ms-settings:privacy-microphone"); break;
        case IDC_NR_SOUNDSET: OpenUrl(L"ms-settings:sound"); break;
        case IDC_NR_USECABLE: {
            std::wstring c = FindDev(gRender, L"CABLE Input");
            if (!c.empty()) { gSet.nrOut = c; FillCombo(IDC_NR_OUT, gRender, gSet.nrOut, gDefOut); UpdateCableUI(); SaveSettings(); if (gNR.running) NrStart(); }
            break;
        }
        case IDC_NR_ON: if (GetCheck(id)) NrStart(); else NrStop(); UpdateTrayTip(); break;
        case IDC_OPT_HOTKEYS: gSet.hotkeys = GetCheck(id); RegisterHotkeys(gSet.hotkeys); break;
        case IDC_OPT_STARTUP: SetStartup(GetCheck(id)); break;
        case IDC_OPT_STARTMIN: gSet.startMin = GetCheck(id); break;
        case IDC_OPT_HIDECLOSE: gSet.hideClose = GetCheck(id); break;
        case IDC_OPT_NRAUTO: gSet.nrAuto = GetCheck(id); break;
        case IDM_SHOW: ShowMain(); break;
        case IDM_MUTEOUT: { IAudioEndpointVolume* v = OpenVol(gDefOut); ToggleMute(v, L"Speakers"); SafeRelease(v); break; }
        case IDM_MUTEIN: { IAudioEndpointVolume* v = OpenVol(gDefIn); ToggleMute(v, L"Microphone"); SafeRelease(v); break; }
        case IDM_NR: NrToggle(false); UpdateTrayTip(); break;
        case IDM_EXIT: DestroyWindow(h); break;
        default:
            if (id >= IDM_DEV0 && id < IDM_DEV0 + (int)gRender.size()) { SetDefaultDevice(gRender[id - IDM_DEV0].id, false); }
        }
        if (id >= IDC_OPT_HOTKEYS && id <= IDC_OPT_NRAUTO) SaveSettings();
        return 0;
    }
    case WM_HOTKEY:
        switch (w) {
        case HK_MICMUTE: { IAudioEndpointVolume* v = OpenVol(DefaultId(gEnum, eCapture, eConsole)); ToggleMute(v, L"Microphone"); SafeRelease(v); break; }
        case HK_OUTMUTE: { IAudioEndpointVolume* v = OpenVol(DefaultId(gEnum, eRender, eConsole)); ToggleMute(v, L"Speakers"); SafeRelease(v); break; }
        case HK_CYCLE: gDefOut = DefaultId(gEnum, eRender, eConsole); CycleOutput(); break;
        case HK_VOLUP: gDefOut = DefaultId(gEnum, eRender, eConsole); NudgeDefaultVolume(0.02f); break;
        case HK_VOLDN: gDefOut = DefaultId(gEnum, eRender, eConsole); NudgeDefaultVolume(-0.02f); break;
        case HK_NR: NrToggle(true); UpdateTrayTip(); break;
        }
        return 0;
    case WM_TIMER:
        if (w == TIMER_POLL) {
            if (!IsWindowVisible(h)) return 0;
            int page = TabCtrl_GetCurSel(gTab);
            if (page == 0) SyncOut();
            else if (page == 1) SyncIn();
            else if (page == 2) {
                SendMessageW(Ctl(IDC_NR_INLVL), PBM_SETPOS, gNR.inLevel.load(), 0);
                SendMessageW(Ctl(IDC_NR_OUTLVL), PBM_SETPOS, gNR.outLevel.load(), 0);
            }
        } else if (w == TIMER_APPS) {
            SetTimer(h, TIMER_APPS, 1500, nullptr);
            if (IsWindowVisible(h) && TabCtrl_GetCurSel(gTab) == 0) RefreshSessions(false);
        }
        return 0;
    case WM_APP_DEVCHG: {
        MSG dummy; while (PeekMessageW(&dummy, h, WM_APP_DEVCHG, WM_APP_DEVCHG, PM_REMOVE)) {}
        RefreshDevices();
        return 0;
    }
    case WM_APP_NRSTATUS: {
        wchar_t* s = (wchar_t*)l;
        SetWindowTextW(Ctl(IDC_NR_STATUS), s);
        if (wcsncmp(s, L"Error", 5) == 0 || wcsncmp(s, L"Stopped", 7) == 0) { gNR.Stop(); NrApplyUI(); }
        delete[] s;
        UpdateTrayTip();
        return 0;
    }
    case WM_APP_TRAY:
        if (LOWORD(l) == WM_LBUTTONUP) { if (IsWindowVisible(h)) ShowWindow(h, SW_HIDE); else ShowMain(); }
        else if (LOWORD(l) == WM_RBUTTONUP) TrayMenu();
        return 0;
    case WM_CTLCOLORSTATIC: {
        // keep labels on the standard dialog background
        HDC dc = (HDC)w; SetBkMode(dc, TRANSPARENT);
        return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
    }
    case WM_CLOSE:
        if (gSet.hideClose) ShowWindow(h, SW_HIDE); else DestroyWindow(h);
        return 0;
    case WM_ENDSESSION:
        if (w) { gNR.Stop(); SaveSettings(); }
        return 0;
    case WM_DESTROY:
        gNR.Stop();
        SaveSettings();
        RegisterHotkeys(false);
        Shell_NotifyIconW(NIM_DELETE, &gNid);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// ---------------------------------------------------------------- entry
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR cmd, int show) {
    HANDLE mtx = CreateMutexW(nullptr, TRUE, L"LiteMixer_SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(L"LiteMixerMain", nullptr);
        if (other) { ShowWindow(other, SW_SHOWNORMAL); SetForegroundWindow(other); }
        return 0;
    }
    gInst = inst;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_TAB_CLASSES | ICC_BAR_CLASSES | ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    HDC dc = GetDC(nullptr); gDpi = GetDeviceCaps(dc, LOGPIXELSY); ReleaseDC(nullptr, dc);
    NONCLIENTMETRICSW ncm = {sizeof(ncm)};
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    gFont = CreateFontIndirectW(&ncm.lfMessageFont);
    LoadSettings();
    gTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    if (FAILED(CoCreateInstance(CLSID_MMDevEnum, nullptr, CLSCTX_ALL, IID_IMMDevEnum, (void**)&gEnum))) {
        MessageBoxW(nullptr, L"Could not access the Windows audio system.", APP_NAME, MB_ICONERROR);
        return 1;
    }

    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = OsdProc; wc.hInstance = inst; wc.lpszClassName = L"LiteMixerOsd";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassExW(&wc);
    gOsd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
                           L"LiteMixerOsd", L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, inst, nullptr);
    SetLayeredWindowAttributes(gOsd, 0, 225, LWA_ALPHA);

    wc.lpfnWndProc = GuideProc; wc.lpszClassName = L"LiteMixerGuide";
    wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    RegisterClassExW(&wc);
    wc.lpfnWndProc = WndProc; wc.lpszClassName = L"LiteMixerMain";
    wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    RegisterClassExW(&wc);

    RECT r = {0, 0, S(500), S(490)};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    AdjustWindowRect(&r, style, FALSE);
    HWND h = CreateWindowExW(0, L"LiteMixerMain", L"LiteMixer", style, CW_USEDEFAULT, CW_USEDEFAULT,
                             r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    gNotify = new DevNotify();
    gEnum->RegisterEndpointNotificationCallback(gNotify);
    RefreshDevices();
    if (gSet.nrAuto) NrStart();

    bool tray = (cmd && wcsstr(cmd, L"/tray")) || gSet.startMin;
    if (!tray) { ShowWindow(h, show); UpdateWindow(h); }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        if (!IsDialogMessageW(h, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    gEnum->UnregisterEndpointNotificationCallback(gNotify);
    gNotify->Release();
    SafeRelease(gOutVol); SafeRelease(gInVol); ReleaseSessions(); SafeRelease(gEnum);
    CoUninitialize();
    ReleaseMutex(mtx);
    return 0;
}
