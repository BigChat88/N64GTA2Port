// DirectInput 7 keyboard and mouse, fed by the N64 controller (main_n64.c).
//
// main_n64.c calls gta2_port_key with DirectInput scan codes; devices expose
// both immediate state (GetDeviceState) and the buffered event queue
// (GetDeviceData) the game uses.
#include <windows.h>
#include <dinput.h>

#include "platform/port_api.h"

extern "C" {
const GUID GUID_XAxis = {0xA36D02E0, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
const GUID GUID_YAxis = {0xA36D02E1, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
const GUID GUID_ZAxis = {0xA36D02E2, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
const GUID GUID_RxAxis = {0xA36D02F4, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
const GUID GUID_RyAxis = {0xA36D02F5, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
const GUID GUID_RzAxis = {0xA36D02E3, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
const GUID GUID_Slider = {0xA36D02E4, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
const GUID GUID_Key = {0x55728220, 0xD33C, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
const GUID GUID_POV = {0xA36D02F2, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
const GUID GUID_SysMouse = {0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
const GUID IID_IDirectInputDevice2A = {0x5944E682, 0xC92E, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
const GUID gta2_diprop_guids[8] = {};
}

namespace
{
bool SameGuid(const GUID& a, const GUID& b)
{
    return memcmp(&a, &b, sizeof(GUID)) == 0;
}

BYTE gKeys[256];
// Keys pressed since the last state read: a tap shorter than one game frame
// still reads as down once (the game polls key state once per frame).
BYTE gLatched[256];
// Of a fixed size, so that it never asks for memory during a game; when full, the oldest one is lost
struct EventQueue
{
    DIDEVICEOBJECTDATA e[32];
    DWORD count = 0;
    DWORD size() const { return count; }
    void clear() { count = 0; }
    void drop(DWORD n)
    {
        count -= n;
        memmove(e, e + n, count * sizeof(e[0]));
    }
    void push_back(const DIDEVICEOBJECTDATA& v)
    {
        if (count == 32)
        {
            drop(1);
        }
        e[count++] = v;
    }
};
EventQueue gKeyEvents;
LONG gMouseDX = 0, gMouseDY = 0, gMouseDZ = 0;
BYTE gMouseButtons[4];
EventQueue gMouseEvents;
DWORD gSequence = 0;

void Push(EventQueue& q, DWORD ofs, DWORD data)
{
    DIDEVICEOBJECTDATA e = {ofs, data, static_cast<DWORD>(gta2_port_now_ms()), ++gSequence};
    q.push_back(e);
}

enum class Kind
{
    Keyboard,
    Mouse
};

class WebDevice final : public IDirectInputDevice2A
{
  public:
    explicit WebDevice(Kind k) : mKind(k)
    {
    }

    HRESULT QueryInterface(REFIID, void** out) override
    {
        AddRef();
        *out = this;
        return S_OK;
    }
    ULONG AddRef() override
    {
        return ++mRefs;
    }
    ULONG Release() override
    {
        const ULONG r = --mRefs;
        if (!r)
        {
            delete this;
        }
        return r;
    }
    HRESULT GetCapabilities(LPVOID) override
    {
        return DI_OK;
    }
    HRESULT EnumObjects(LPVOID, LPVOID, DWORD) override
    {
        return DI_OK;
    }
    HRESULT GetProperty(REFGUID, LPDIPROPHEADER) override
    {
        return DIERR_UNSUPPORTED;
    }
    HRESULT SetProperty(REFGUID, LPCDIPROPHEADER) override
    {
        return DI_OK;
    }
    HRESULT Acquire() override
    {
        mAcquired = true;
        return DI_OK;
    }
    HRESULT Unacquire() override
    {
        mAcquired = false;
        return DI_OK;
    }
    HRESULT GetDeviceState(DWORD size, LPVOID data) override
    {
        if (!mAcquired)
        {
            return DIERR_NOTACQUIRED;
        }
        if (mKind == Kind::Keyboard)
        {
            BYTE state[256];
            for (int i = 0; i < 256; ++i)
            {
                state[i] = gKeys[i] | gLatched[i];
            }
            memset(gLatched, 0, sizeof(gLatched));
            memcpy(data, state, size < sizeof(state) ? size : sizeof(state));
        }
        else
        {
            DIMOUSESTATE s = {gMouseDX, gMouseDY, gMouseDZ, {gMouseButtons[0], gMouseButtons[1], gMouseButtons[2], gMouseButtons[3]}};
            gMouseDX = gMouseDY = gMouseDZ = 0;
            memcpy(data, &s, size < sizeof(s) ? size : sizeof(s));
        }
        return DI_OK;
    }
    HRESULT GetDeviceData(DWORD objSize, LPDIDEVICEOBJECTDATA out, LPDWORD inOut, DWORD flags) override
    {
        if (!mAcquired)
        {
            return DIERR_NOTACQUIRED;
        }
        EventQueue& q = mKind == Kind::Keyboard ? gKeyEvents : gMouseEvents;
        const DWORD want = *inOut;
        DWORD n = 0;
        for (; n < want && n < q.size(); ++n)
        {
            if (out)
            {
                memcpy(reinterpret_cast<BYTE*>(out) + n * objSize, &q.e[n], sizeof(DIDEVICEOBJECTDATA));
            }
        }
        if (!(flags & DIGDD_PEEK))
        {
            q.drop(n);
        }
        *inOut = n;
        return DI_OK;
    }
    HRESULT SetDataFormat(LPCDIDATAFORMAT) override
    {
        return DI_OK;
    }
    HRESULT SetEventNotification(HANDLE) override
    {
        return DI_OK;
    }
    HRESULT SetCooperativeLevel(HWND, DWORD) override
    {
        return DI_OK;
    }
    HRESULT GetObjectInfo(LPVOID, DWORD, DWORD) override
    {
        return DIERR_UNSUPPORTED;
    }
    HRESULT GetDeviceInfo(LPDIDEVICEINSTANCEA info) override
    {
        memset(info, 0, sizeof(*info));
        info->dwSize = sizeof(*info);
        info->dwDevType = mKind == Kind::Keyboard ? DIDEVTYPE_KEYBOARD : DIDEVTYPE_MOUSE;
        strcpy(info->tszInstanceName, mKind == Kind::Keyboard ? "Keyboard" : "Mouse");
        strcpy(info->tszProductName, info->tszInstanceName);
        return DI_OK;
    }
    HRESULT RunControlPanel(HWND, DWORD) override
    {
        return DI_OK;
    }
    HRESULT Initialize(HINSTANCE, DWORD, REFGUID) override
    {
        return DI_OK;
    }
    HRESULT CreateEffect(REFGUID, LPVOID, LPVOID*, LPUNKNOWN) override
    {
        return DIERR_UNSUPPORTED;
    }
    HRESULT EnumEffects(LPVOID, LPVOID, DWORD) override
    {
        return DI_OK;
    }
    HRESULT GetEffectInfo(LPVOID, REFGUID) override
    {
        return DIERR_UNSUPPORTED;
    }
    HRESULT GetForceFeedbackState(LPDWORD) override
    {
        return DIERR_UNSUPPORTED;
    }
    HRESULT SendForceFeedbackCommand(DWORD) override
    {
        return DIERR_UNSUPPORTED;
    }
    HRESULT EnumCreatedEffectObjects(LPVOID, LPVOID, DWORD) override
    {
        return DI_OK;
    }
    HRESULT Escape(LPVOID) override
    {
        return DIERR_UNSUPPORTED;
    }
    HRESULT Poll() override
    {
        return DI_NOEFFECT;
    }
    HRESULT SendDeviceData(DWORD, LPVOID, LPDWORD, DWORD) override
    {
        return DIERR_UNSUPPORTED;
    }

  private:
    Kind mKind;
    ULONG mRefs = 1;
    bool mAcquired = false;
};

class WebDirectInput final : public IDirectInputA
{
  public:
    HRESULT QueryInterface(REFIID, void** out) override
    {
        *out = this;
        return S_OK;
    }
    ULONG AddRef() override
    {
        return 1;
    }
    ULONG Release() override
    {
        return 1;
    }
    HRESULT CreateDevice(REFGUID guid, IDirectInputDeviceA** out, LPUNKNOWN) override
    {
        if (SameGuid(guid, GUID_SysKeyboard))
        {
            *out = new WebDevice(Kind::Keyboard);
            return DI_OK;
        }
        if (SameGuid(guid, GUID_SysMouse))
        {
            *out = new WebDevice(Kind::Mouse);
            return DI_OK;
        }
        *out = nullptr;
        return DIERR_DEVICENOTREG;
    }
    HRESULT EnumDevices(DWORD, LPDIENUMDEVICESCALLBACKA, LPVOID, DWORD) override
    {
        return DI_OK; // no game controllers yet
    }
    HRESULT GetDeviceStatus(REFGUID) override
    {
        return DI_OK;
    }
    HRESULT RunControlPanel(HWND, DWORD) override
    {
        return DI_OK;
    }
    HRESULT Initialize(HINSTANCE, DWORD) override
    {
        return DI_OK;
    }
};
WebDirectInput gDirectInput;
} // namespace

extern "C" {

HRESULT DirectInputCreateA(HINSTANCE, DWORD, LPDIRECTINPUTA* out, LPUNKNOWN)
{
    *out = &gDirectInput;
    return DI_OK;
}

// Input entry points. scancode is a DirectInput DIK_* code, vk a Win32
// virtual-key code, ch the typed character (0 if none).
void gta2_port_key(int scancode, int vk, int down, int ch)
{
    if (scancode > 0 && scancode < 256)
    {
        const BYTE state = down ? 0x80 : 0x00;
        if (gKeys[scancode] != state || down)
        {
            Push(gKeyEvents, static_cast<DWORD>(scancode), state);
        }
        gKeys[scancode] = state;
        if (down)
        {
            gLatched[scancode] = 0x80;
        }
    }
    const LPARAM lp = 1 | (static_cast<LPARAM>(scancode & 0xFF) << 16) | (down ? 0 : (3u << 30));
    gta2_port_post_message(down ? WM_KEYDOWN : WM_KEYUP, static_cast<WPARAM>(vk), lp);
    if (down && ch)
    {
        gta2_port_post_message(WM_CHAR, static_cast<WPARAM>(ch), lp);
    }
}

// Going from a game to the menu: nothing pressed so far may count there. The menu reads the keyboard by state, so a tap kept in gLatched
// (the game itself reads events and leaves them there, e.g. C-up to enter a car) reached its first read as a new Enter and picked
// the option selected on the results page, which restarts the level. A button still held is not seen until it is pressed again.
void gta2_port_forget_keys()
{
    gKeyEvents.clear();
    memset(gLatched, 0, sizeof(gLatched));
    memset(gKeys, 0, sizeof(gKeys));
}

// Empties the keyboard event queue (GetDeviceData). In the menu the game reads the keyboard by state and the queue fills with old Enter/Esc/arrows;
// when the match started the game read them all at once (e.g.: a B in the menu became ESC = "quit game", and the next Enter confirmed).
// with_latched != 0 also clears pending short taps (use only in game, never in the menu).
void gta2_port_flush_key_events(int with_latched)
{
    gKeyEvents.clear();
    if (with_latched)
    {
        memset(gLatched, 0, sizeof(gLatched));
    }
}

} // extern "C"
