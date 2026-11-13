// core/input/dinput_stub.cpp - the missing-mouse fallback (see dinput_stub.h).
// Included by the unity build (src/mod/dishonoredvr.cpp) under the pad lane.
//
// Two hooks, both installed without touching engine code:
//   1. DllMain swaps the exe's DINPUT8!DirectInput8Create import (kDI8CreateSlot)
//      for a wrapper. The slot may point at the Dishonored Mod Loader's
//      dinput8.dll proxy; the wrapper calls whatever was there, so the loader
//      keeps working.
//   2. The wrapper patches CreateDevice (vtable slot 3) of the IDirectInput8 it
//      hands back. That CreateDevice calls the original, and only when the
//      system mouse or keyboard could not be created does it hand back a
//      StubDevice instead of the null the engine would dereference.
// [Input] StubMissingMouse=0 turns the fallback off (the hooks still log what
// the real CreateDevice returned). The ini is read at the first
// Direct3DCreate9, which the engine calls (0x9ca1b4) before DirectInput8Create
// (0x9ca1e9), so the key is in force for the one call that matters.
#include "core/input/dinput_stub.h"

typedef HRESULT (WINAPI* DI8Create_t)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
typedef HRESULT (STDMETHODCALLTYPE* DICreateDevice_t)(void* self, REFGUID, void** dev, LPUNKNOWN);

static DI8Create_t g_realDI8Create = nullptr;
static bool g_diHooked = false;
// One original per vtable patched (the A and W interfaces have their own).
static struct { void* vtbl; DICreateDevice_t orig; } g_diCreateDev[4] = {};
static CRITICAL_SECTION g_diLock;

static DICreateDevice_t DIOrigFor(void* self)
{
    void* vt = self ? *(void**)self : nullptr;
    for (auto& e : g_diCreateDev)
        if (e.vtbl == vt) return e.orig;
    return nullptr;
}

static HRESULT STDMETHODCALLTYPE hkDICreateDevice(void* self, REFGUID guid, void** dev, LPUNKNOWN outer)
{
    DICreateDevice_t orig = DIOrigFor(self);
    if (!orig) {
        // Cannot happen (we only patch vtables we recorded); refuse rather
        // than jump to null.
        DVR_LOG(DVR_CAT, ::dvr::log::Level::Error,
                "input: CreateDevice hook reached for an unrecorded vtable %p - refusing the call",
                self ? *(void**)self : nullptr);
        if (dev) *dev = nullptr;
        return E_FAIL;
    }
    HRESULT hr = orig(self, guid, dev, outer);
    dvr::distub::Kind kind = dvr::distub::kind_of(guid);
    if (kind == dvr::distub::Kind::other) return hr;
    void* real = dev ? *dev : nullptr;
    dvr::distub::Outcome o = dvr::distub::create_device_fallback(hr, guid, dev, g_diStubMissing);
    if (o.stubbed) {
        DVR_LOG(DVR_CAT, ::dvr::log::Level::Warn,
                "input: NO %s - DirectInput CreateDevice returned 0x%08lx (device %p); handing the engine a "
                "stand-in that never moves, so it does not crash at startup (Dishonored.exe+0x5ca20b). "
                "Windows reports SM_MOUSEPRESENT=%d. Plug a mouse in to use one; [Input] StubMissingMouse=0 "
                "turns this off",
                dvr::distub::kind_name(kind), (unsigned long)hr, real, GetSystemMetrics(SM_MOUSEPRESENT));
    } else if (SUCCEEDED(hr) && real) {
        Log("input: %s created by DirectInput (device %p) - the real device is used, no stand-in",
            dvr::distub::kind_name(kind), real);
    } else {
        DVR_LOG(DVR_CAT, ::dvr::log::Level::Warn,
                "input: %s NOT created (CreateDevice 0x%08lx) and the stand-in is OFF ([Input] "
                "StubMissingMouse=0) - the engine is about to dereference a null device",
                dvr::distub::kind_name(kind), (unsigned long)hr);
    }
    return o.hr;
}

static void DIHookInterface(void* di, REFIID riid)
{
    if (!di) return;
    void* vt = *(void**)di;
    EnterCriticalSection(&g_diLock);
    bool known = false;
    int freeSlot = -1;
    for (int i = 0; i < 4; ++i) {
        if (g_diCreateDev[i].vtbl == vt) known = true;
        else if (!g_diCreateDev[i].vtbl && freeSlot < 0) freeSlot = i;
    }
    if (!known) {
        if (freeSlot < 0) {
            DVR_LOG(DVR_CAT, ::dvr::log::Level::Warn,
                    "input: a fifth DirectInput vtable %p (%s) - not hooked, no stand-in for it",
                    vt, dvr::distub::iid_name(riid));
        } else {
            void* cur = ((void**)vt)[3];
            void* prev = PatchVtable(di, 3, (void*)&hkDICreateDevice);
            if (prev) {
                g_diCreateDev[freeSlot].vtbl = vt;
                g_diCreateDev[freeSlot].orig = (DICreateDevice_t)prev;
                Log("input: %s %p CreateDevice hooked (vtable %p, original %p) - stand-in for a missing "
                    "mouse/keyboard %s", dvr::distub::iid_name(riid), di, vt, prev,
                    g_diStubMissing ? "ON" : "OFF ([Input] StubMissingMouse=0)");
            } else {
                DVR_LOG(DVR_CAT, ::dvr::log::Level::Warn,
                        "input: could not patch CreateDevice on vtable %p (slot held %p) - no stand-in; "
                        "a PC without a mouse will still crash at startup", vt, cur);
            }
        }
    }
    LeaveCriticalSection(&g_diLock);
}

static HRESULT WINAPI hkDirectInput8Create(HINSTANCE inst, DWORD ver, REFIID riid, LPVOID* out, LPUNKNOWN outer)
{
    HRESULT hr = g_realDI8Create ? g_realDI8Create(inst, ver, riid, out, outer) : E_FAIL;
    Log("input: DirectInput8Create(version 0x%04lx, %s) -> 0x%08lx, object %p; SM_MOUSEPRESENT=%d",
        (unsigned long)ver, dvr::distub::iid_name(riid), (unsigned long)hr, out ? *out : nullptr,
        GetSystemMetrics(SM_MOUSEPRESENT));
    if (SUCCEEDED(hr) && out && *out) DIHookInterface(*out, riid);
    return hr;
}

// DllMain, loader lock: kernel32 only (the IAT walk and VirtualProtect). The
// exe's imports are already snapped, the same as for the XInput hook.
static void DInputStubInstall()
{
    if (g_diHooked) return;
    InitializeCriticalSection(&g_diLock);
    void** slot = FindIatSlot("DINPUT8.dll", "DirectInput8Create");
    if (!slot) {
        Log("input: Dishonored.exe imports no DINPUT8!DirectInput8Create - no missing-mouse stand-in");
        return;
    }
    if ((uintptr_t)slot != kDI8CreateSlot)
        DVR_LOG(DVR_CAT, ::dvr::log::Level::Warn,
                "input: DirectInput8Create import slot is %p, not the documented 0x%08lx (a different exe?) - "
                "using the one the import table names", (void*)slot, (unsigned long)kDI8CreateSlot);
    void* prev = ::dvr::hooks::patch_iat_slot(slot, (void*)&hkDirectInput8Create);
    if (!prev) {
        DVR_LOG(DVR_CAT, ::dvr::log::Level::Warn,
                "input: could not patch the DirectInput8Create import (%lu) - no missing-mouse stand-in",
                GetLastError());
        return;
    }
    g_realDI8Create = (DI8Create_t)prev;
    g_diHooked = true;
    HMODULE owner = nullptr;
    char ownerPath[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)prev, &owner) && owner)
        GetModuleFileNameA(owner, ownerPath, MAX_PATH);
    // No user32 here (loader lock): the mouse count is logged at the call.
    Log("input: DirectInput8Create import hooked (slot %p, was %p in %s)", (void*)slot, prev, ownerPath);
}
