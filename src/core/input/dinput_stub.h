// core/input/dinput_stub.h - a stand-in DirectInput device for a PC with no
// mouse (or no keyboard) attached.
//
// UWindowsClient::Init (0x9c9d50) creates the system mouse with
// IDirectInput8::CreateDevice(GUID_SysMouse) and never checks the result: the
// next instruction (0x9ca20b) calls SetDataFormat through the null pointer and
// the engine reports "Fatal error!" before the first frame. Windows refuses
// that device when no mouse is present at all (GetSystemMetrics(SM_MOUSEPRESENT)
// = 0), which is a real setup for a headset-only player: the PC sits in another
// room and is driven through Virtual Desktop.
//
// The fallback: only when CreateDevice FAILS for the system mouse or keyboard,
// hand back this device instead. It accepts every setup call, reads as a device
// that never moves, and reports nothing to read. A PC with a real mouse never
// sees it. The engine calls exactly these on the mouse (census of the 27
// references to its pointer 0x145bd88 in Dishonored.exe): SetDataFormat
// (+0x2c), SetCooperativeLevel (+0x34), SetProperty (+0x18, the buffer size),
// Acquire (+0x1c), Unacquire (+0x20), Poll (+0x64), GetDeviceData (+0x28) and
// Release (+0x08). Every other method is still safe to call.
//
// Header-only and engine-free so tools/dinput-stub-tests.cpp can run it on the
// host; the IAT and vtable glue lives in dinput_stub.cpp.
#pragma once
#ifndef DIRECTINPUT_VERSION
#define DIRECTINPUT_VERSION 0x0800
#endif
#include <windows.h>
#include <dinput.h>
#include <string.h>

namespace dvr::distub {

// Spelled out so nothing needs dxguid.lib.
static const GUID kSysMouse    = {0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
static const GUID kSysKeyboard = {0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
static const GUID kIidDevice8A = {0x54D41080, 0xDC15, 0x4833, {0xA4, 0x1B, 0x74, 0x8F, 0x73, 0xA3, 0x81, 0x79}};
static const GUID kIidDevice8W = {0x54D41081, 0xDC15, 0x4833, {0xA4, 0x1B, 0x74, 0x8F, 0x73, 0xA3, 0x81, 0x79}};
static const GUID kIidInput8A  = {0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
static const GUID kIidInput8W  = {0xBF798031, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
static const GUID kIidUnknown  = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

enum class Kind { other, mouse, keyboard };

inline Kind kind_of(const GUID& g)
{
    if (IsEqualGUID(g, kSysMouse)) return Kind::mouse;
    if (IsEqualGUID(g, kSysKeyboard)) return Kind::keyboard;
    return Kind::other;
}

inline const char* kind_name(Kind k)
{
    return k == Kind::mouse ? "system mouse" : k == Kind::keyboard ? "system keyboard" : "other device";
}

inline const char* iid_name(const GUID& g)
{
    if (IsEqualGUID(g, kIidInput8W)) return "IDirectInput8W";
    if (IsEqualGUID(g, kIidInput8A)) return "IDirectInput8A";
    return "unknown interface";
}

// The A and W device interfaces share one vtable layout; the methods that differ
// only in string types are the ones this device refuses, so one class serves
// both.
class StubDevice final : public IDirectInputDevice8W {
public:
    explicit StubDevice(Kind k) : kind_(k) {}
    Kind kind() const { return kind_; }
    LONG refs() const { return refs_; }

    // IUnknown
    STDMETHOD(QueryInterface)(REFIID riid, LPVOID* out) override
    {
        if (!out) return E_POINTER;
        if (IsEqualGUID(riid, kIidUnknown) || IsEqualGUID(riid, kIidDevice8A) || IsEqualGUID(riid, kIidDevice8W)) {
            *out = this;
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHOD_(ULONG, AddRef)() override { return (ULONG)InterlockedIncrement(&refs_); }
    STDMETHOD_(ULONG, Release)() override
    {
        LONG n = InterlockedDecrement(&refs_);
        if (n == 0) delete this;
        return (ULONG)(n < 0 ? 0 : n);
    }

    // The ones the engine calls.
    STDMETHOD(GetCapabilities)(LPDIDEVCAPS caps) override
    {
        if (!caps || caps->dwSize < sizeof(DIDEVCAPS_DX3)) return DIERR_INVALIDPARAM;
        DWORD size = caps->dwSize;
        memset(caps, 0, size);
        caps->dwSize = size;
        caps->dwFlags = DIDC_ATTACHED | DIDC_EMULATED;
        if (kind_ == Kind::mouse) {
            caps->dwDevType = DI8DEVTYPE_MOUSE | (DI8DEVTYPEMOUSE_UNKNOWN << 8);
            caps->dwAxes = 3;
            caps->dwButtons = 4;
        } else {
            caps->dwDevType = DI8DEVTYPE_KEYBOARD | (DI8DEVTYPEKEYBOARD_PCENH << 8);
            caps->dwButtons = 128;
        }
        return DI_OK;
    }
    STDMETHOD(SetProperty)(REFGUID, LPCDIPROPHEADER) override { return DI_OK; }
    STDMETHOD(Acquire)() override { return DI_OK; }
    STDMETHOD(Unacquire)() override { return DI_OK; }
    STDMETHOD(GetDeviceState)(DWORD cb, LPVOID data) override
    {
        if (!data) return DIERR_INVALIDPARAM;
        memset(data, 0, cb);
        return DI_OK;
    }
    STDMETHOD(GetDeviceData)(DWORD, LPDIDEVICEOBJECTDATA, LPDWORD inOut, DWORD) override
    {
        if (!inOut) return DIERR_INVALIDPARAM;
        *inOut = 0;   // nothing buffered, ever
        return DI_OK;
    }
    STDMETHOD(SetDataFormat)(LPCDIDATAFORMAT) override { return DI_OK; }
    STDMETHOD(SetEventNotification)(HANDLE) override { return DI_OK; }
    STDMETHOD(SetCooperativeLevel)(HWND, DWORD) override { return DI_OK; }
    STDMETHOD(Poll)() override { return DI_NOEFFECT; }

    // Never called by the engine: safe refusals.
    STDMETHOD(EnumObjects)(LPDIENUMDEVICEOBJECTSCALLBACKW, LPVOID, DWORD) override { return DI_OK; }
    STDMETHOD(GetProperty)(REFGUID, LPDIPROPHEADER) override { return DIERR_UNSUPPORTED; }
    STDMETHOD(GetObjectInfo)(LPDIDEVICEOBJECTINSTANCEW, DWORD, DWORD) override { return DIERR_OBJECTNOTFOUND; }
    STDMETHOD(GetDeviceInfo)(LPDIDEVICEINSTANCEW) override { return E_NOTIMPL; }
    STDMETHOD(RunControlPanel)(HWND, DWORD) override { return DI_OK; }
    STDMETHOD(Initialize)(HINSTANCE, DWORD, REFGUID) override { return DI_OK; }
    STDMETHOD(CreateEffect)(REFGUID, LPCDIEFFECT, LPDIRECTINPUTEFFECT* out, LPUNKNOWN) override
    {
        if (out) *out = nullptr;
        return DIERR_UNSUPPORTED;
    }
    STDMETHOD(EnumEffects)(LPDIENUMEFFECTSCALLBACKW, LPVOID, DWORD) override { return DI_OK; }
    STDMETHOD(GetEffectInfo)(LPDIEFFECTINFOW, REFGUID) override { return DIERR_UNSUPPORTED; }
    STDMETHOD(GetForceFeedbackState)(LPDWORD) override { return DIERR_UNSUPPORTED; }
    STDMETHOD(SendForceFeedbackCommand)(DWORD) override { return DIERR_UNSUPPORTED; }
    STDMETHOD(EnumCreatedEffectObjects)(LPDIENUMCREATEDEFFECTOBJECTSCALLBACK, LPVOID, DWORD) override { return DI_OK; }
    STDMETHOD(Escape)(LPDIEFFESCAPE) override { return E_NOTIMPL; }
    STDMETHOD(SendDeviceData)(DWORD, LPCDIDEVICEOBJECTDATA, LPDWORD inOut, DWORD) override
    {
        if (inOut) *inOut = 0;
        return DI_OK;
    }
    STDMETHOD(EnumEffectsInFile)(LPCWSTR, LPDIENUMEFFECTSINFILECALLBACK, LPVOID, DWORD) override { return DIERR_UNSUPPORTED; }
    STDMETHOD(WriteEffectToFile)(LPCWSTR, DWORD, LPDIFILEEFFECT, DWORD) override { return DIERR_UNSUPPORTED; }
    STDMETHOD(BuildActionMap)(LPDIACTIONFORMATW, LPCWSTR, DWORD) override { return DIERR_UNSUPPORTED; }
    STDMETHOD(SetActionMap)(LPDIACTIONFORMATW, LPCWSTR, DWORD) override { return DIERR_UNSUPPORTED; }
    STDMETHOD(GetImageInfo)(LPDIDEVICEIMAGEINFOHEADERW) override { return DIERR_UNSUPPORTED; }

private:
    ~StubDevice() = default;
    Kind kind_;
    volatile LONG refs_ = 1;
};

// The decision after the real CreateDevice returned. Returns the HRESULT to
// give the caller and says whether a stub was handed out. A success with a
// real device is never touched; neither is a failure for any device other
// than the system mouse and keyboard, nor any failure while disabled.
struct Outcome {
    HRESULT hr;
    bool stubbed;
    Kind kind;
};

inline Outcome create_device_fallback(HRESULT realHr, const GUID& guid, void** out, bool enabled)
{
    Kind k = kind_of(guid);
    bool got = SUCCEEDED(realHr) && out && *out;
    if (got || !enabled || k == Kind::other || !out) return {realHr, false, k};
    *out = static_cast<IDirectInputDevice8W*>(new StubDevice(k));
    return {DI_OK, true, k};
}

} // namespace dvr::distub
