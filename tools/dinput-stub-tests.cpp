// Host tests for the missing-mouse stand-in (src/core/input/dinput_stub.h),
// compiled against the production header by tools/dinput-stub-host.ps1.
//
// The decision is driven with the HRESULTs a real CreateDevice gives, and the
// stand-in is then driven through the exact call sequence UWindowsClient::Init
// and the per-frame input path make on the mouse (Dishonored.exe 0x9ca1f3 ..
// 0x9ca25e, then Poll/Acquire/GetDeviceData/Unacquire/Release), through the
// raw vtable offsets the engine uses, so a slot shift in the class fails here.
#include "core/input/dinput_stub.h"

#include <stdio.h>
#include <string.h>

using namespace dvr::distub;

static int g_fail = 0, g_checks = 0;
static void check(bool ok, const char* what)
{
    ++g_checks;
    if (!ok) { ++g_fail; printf("FAIL: %s\n", what); }
}

static const GUID kSysJoystick = {0x6F1D2B70, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};

// Calls through the vtable byte offset, as the engine's code does.
template <typename Fn> static Fn slot(void* obj, int byteOffset)
{
    return (Fn)(*(void***)obj)[byteOffset / 4];
}

typedef HRESULT(STDMETHODCALLTYPE* SetDataFormat_t)(void*, LPCDIDATAFORMAT);
typedef HRESULT(STDMETHODCALLTYPE* SetProperty_t)(void*, REFGUID, LPCDIPROPHEADER);
typedef HRESULT(STDMETHODCALLTYPE* SetCoop_t)(void*, HWND, DWORD);
typedef HRESULT(STDMETHODCALLTYPE* NoArg_t)(void*);
typedef HRESULT(STDMETHODCALLTYPE* GetData_t)(void*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
typedef HRESULT(STDMETHODCALLTYPE* GetState_t)(void*, DWORD, LPVOID);
typedef ULONG(STDMETHODCALLTYPE* Release_t)(void*);

int main()
{
    // 1. A real device is never replaced, enabled or not.
    {
        void* real = (void*)0x1234;
        void* out = real;
        Outcome o = create_device_fallback(DI_OK, kSysMouse, &out, true);
        check(!o.stubbed && o.hr == DI_OK && out == real, "real mouse kept");
    }
    // 2. Failed mouse -> stand-in, S_OK, non-null. The HRESULTs Windows gives.
    const HRESULT fails[] = {DIERR_DEVICENOTREG, DIERR_NOTINITIALIZED, E_FAIL, DIERR_NOINTERFACE};
    for (HRESULT f : fails) {
        void* out = nullptr;
        Outcome o = create_device_fallback(f, kSysMouse, &out, true);
        check(o.stubbed && o.hr == DI_OK && out != nullptr && o.kind == Kind::mouse, "failed mouse stubbed");
        if (out) ((IDirectInputDevice8W*)out)->Release();
    }
    // 3. "Success" with a null device is treated as a failure.
    {
        void* out = nullptr;
        Outcome o = create_device_fallback(DI_OK, kSysMouse, &out, true);
        check(o.stubbed && out, "S_OK + null device stubbed");
        if (out) ((IDirectInputDevice8W*)out)->Release();
    }
    // 4. Keyboard too; a joystick or any other device never.
    {
        void* out = nullptr;
        Outcome o = create_device_fallback(DIERR_DEVICENOTREG, kSysKeyboard, &out, true);
        check(o.stubbed && o.kind == Kind::keyboard && out, "failed keyboard stubbed");
        if (out) ((IDirectInputDevice8W*)out)->Release();
        out = nullptr;
        o = create_device_fallback(DIERR_DEVICENOTREG, kSysJoystick, &out, true);
        check(!o.stubbed && o.hr == DIERR_DEVICENOTREG && !out, "joystick failure passed through");
    }
    // 5. Disabled: the failure goes through unchanged.
    {
        void* out = nullptr;
        Outcome o = create_device_fallback(DIERR_DEVICENOTREG, kSysMouse, &out, false);
        check(!o.stubbed && o.hr == DIERR_DEVICENOTREG && !out, "disabled passes the failure through");
    }
    // 6. A null out pointer is never written.
    {
        Outcome o = create_device_fallback(E_FAIL, kSysMouse, nullptr, true);
        check(!o.stubbed && o.hr == E_FAIL, "null out pointer left alone");
    }

    // 7. The engine's sequence on the stand-in, through raw vtable offsets.
    void* dev = nullptr;
    create_device_fallback(DIERR_DEVICENOTREG, kSysMouse, &dev, true);
    check(dev != nullptr, "stand-in for the sequence");
    if (dev) {
        DIDATAFORMAT fmt = {sizeof(DIDATAFORMAT), sizeof(DIOBJECTDATAFORMAT), DIDF_RELAXIS, sizeof(DIMOUSESTATE), 0, nullptr};
        check(slot<SetDataFormat_t>(dev, 0x2c)(dev, &fmt) == DI_OK, "+0x2c SetDataFormat");
        DIPROPDWORD buf = {};
        buf.diph.dwSize = sizeof(buf);
        buf.diph.dwHeaderSize = sizeof(DIPROPHEADER);
        buf.diph.dwHow = DIPH_DEVICE;
        buf.dwData = 0x3ff;   // the engine's buffer size (0x9ca235)
        check(slot<SetProperty_t>(dev, 0x18)(dev, DIPROP_BUFFERSIZE, &buf.diph) == DI_OK, "+0x18 SetProperty(BUFFERSIZE)");
        check(slot<SetCoop_t>(dev, 0x34)(dev, nullptr, DISCL_FOREGROUND | DISCL_NONEXCLUSIVE) == DI_OK, "+0x34 SetCooperativeLevel");
        check(slot<NoArg_t>(dev, 0x1c)(dev) == DI_OK, "+0x1c Acquire");
        check(slot<NoArg_t>(dev, 0x64)(dev) == DI_NOEFFECT, "+0x64 Poll -> DI_NOEFFECT");
        DIDEVICEOBJECTDATA rec[16];
        memset(rec, 0xcd, sizeof(rec));
        DWORD n = 16;
        HRESULT hr = slot<GetData_t>(dev, 0x28)(dev, sizeof(DIDEVICEOBJECTDATA), rec, &n, 0);
        check(hr == DI_OK && n == 0, "+0x28 GetDeviceData -> 0 records");
        n = INFINITE;   // the engine's flush form (0x9c34d5: count -1, no buffer)
        hr = slot<GetData_t>(dev, 0x28)(dev, sizeof(DIDEVICEOBJECTDATA), nullptr, &n, 0);
        check(hr == DI_OK && n == 0, "+0x28 GetDeviceData flush");
        DIMOUSESTATE2 st;
        memset(&st, 0xcd, sizeof(st));
        check(slot<GetState_t>(dev, 0x24)(dev, sizeof(st), &st) == DI_OK && st.lX == 0 && st.lY == 0 && st.rgbButtons[0] == 0,
              "+0x24 GetDeviceState zero-filled");
        DIDEVCAPS caps = {};
        caps.dwSize = sizeof(caps);
        check(((IDirectInputDevice8W*)dev)->GetCapabilities(&caps) == DI_OK && GET_DIDEVICE_TYPE(caps.dwDevType) == DI8DEVTYPE_MOUSE,
              "+0x0c GetCapabilities says mouse");
        check(slot<NoArg_t>(dev, 0x20)(dev) == DI_OK, "+0x20 Unacquire");
        IDirectInputDevice8W* q = nullptr;
        check(((IDirectInputDevice8W*)dev)->QueryInterface(kIidDevice8A, (void**)&q) == S_OK && q == dev, "QueryInterface 8A");
        check(((StubDevice*)dev)->refs() == 2, "QueryInterface added a ref");
        check(slot<Release_t>(dev, 0x08)(dev) == 1, "+0x08 Release -> 1");
        check(slot<Release_t>(dev, 0x08)(dev) == 0, "+0x08 Release -> 0 (freed)");
    }

    printf("dinput-stub: %d of %d checks passed\n", g_checks - g_fail, g_checks);
    return g_fail ? 1 : 0;
}
