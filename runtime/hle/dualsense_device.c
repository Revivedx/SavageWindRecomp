// Which sound device is this DualSense's? Over USB each one is also a sound card with four channels
// (dualsense_haptics.c). With two connected, the first card found played the sound and the haptics whichever controller
// was in use, and the speaker was on in the other: silence in the hands, and the first controller shook (#1676).
//
// Windows gives every part of one physical device the same container id: the controller's HID interface (the path SDL
// gives) and its sound card. SDL doesn't tell the id of its sound devices, but names them as Windows does, and Windows
// numbers cards of the same model ("Speakers (2- DualSense Wireless Controller)"): the id leads to the card's name, the
// name to SDL's device. Elsewhere, or when two cards have the same name, it can't be told: the first one, with a line in
// the log.
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../dualsense_device.h"
#include "../dualsense_speaker.h"
#include "../rt.h"

#define MAX_CARDS 32

typedef struct {
    char name[256];         // as SDL has it
    uint8_t container[16];  // the physical device it is in
} Card;

#if defined(DS_DEVICE_TEST)
static bool pad_container(const char *path, uint8_t out[16]);
static int cards_list(Card *out, int max);
#elif defined(_WIN32)
#define COBJMACROS
#include <windows.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <cfgmgr32.h>

static const DEVPROPKEY k_instance = {{0x78c34fc8, 0x104a, 0x4aca, {0x9e, 0xa4, 0x52, 0x4d, 0x52, 0x99, 0x6e, 0x57}}, 256};
static const DEVPROPKEY k_container = {{0x8c7ed206, 0x3f8a, 0x4827, {0xb3, 0xab, 0xae, 0x9e, 0x1f, 0xae, 0xfc, 0x6c}}, 2};

static bool node_container(WCHAR *instance, uint8_t out[16]) {
    DEVINST node;
    DEVPROPTYPE type;
    GUID id;
    ULONG size = sizeof id;
    if (CM_Locate_DevNodeW(&node, instance, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS ||
        CM_Get_DevNode_PropertyW(node, &k_container, &type, (BYTE *)&id, &size, 0) != CR_SUCCESS ||
        type != DEVPROP_TYPE_GUID)
        return false;
    memcpy(out, &id, 16);
    return true;
}

static bool pad_container(const char *path, uint8_t out[16]) {
    WCHAR wide[512], instance[MAX_DEVICE_ID_LEN + 1] = {0};
    DEVPROPTYPE type;
    ULONG size = sizeof instance - sizeof *instance;
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 512)) return false;
    if (CM_Get_Device_Interface_PropertyW(wide, &k_instance, &type, (BYTE *)instance, &size, 0) != CR_SUCCESS ||
        type != DEVPROP_TYPE_STRING)
        return false;
    return node_container(instance, out);
}

static int cards_list(Card *out, int max) {
    static const GUID k_clsid_enum = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
    static const GUID k_iid_enum   = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
    static const PROPERTYKEY k_name = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
    int n = 0;
    bool uninit = SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED));
    IMMDeviceEnumerator *en = NULL;
    IMMDeviceCollection *all = NULL;
    UINT count = 0;
    if (SUCCEEDED(CoCreateInstance(&k_clsid_enum, NULL, CLSCTX_ALL, &k_iid_enum, (void **)&en)) && en &&
        SUCCEEDED(IMMDeviceEnumerator_EnumAudioEndpoints(en, eRender, DEVICE_STATE_ACTIVE, &all)) && all)
        IMMDeviceCollection_GetCount(all, &count);
    for (UINT i = 0; i < count && n < max; i++) {
        IMMDevice *dev = NULL;
        IPropertyStore *ps = NULL;
        LPWSTR id = NULL;
        if (FAILED(IMMDeviceCollection_Item(all, i, &dev)) || !dev) continue;
        if (SUCCEEDED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &ps)) && ps) {
            PROPVARIANT v;
            PropVariantInit(&v);
            WCHAR instance[MAX_DEVICE_ID_LEN + 1];
            if (SUCCEEDED(IPropertyStore_GetValue(ps, &k_name, &v)) && v.vt == VT_LPWSTR && v.pwszVal &&
                WideCharToMultiByte(CP_UTF8, 0, v.pwszVal, -1, out[n].name, sizeof out[n].name, NULL, NULL) > 1 &&
                SUCCEEDED(IMMDevice_GetId(dev, &id)) && id &&
                swprintf(instance, MAX_DEVICE_ID_LEN + 1, L"SWD\\MMDEVAPI\\%ls", id) > 0) {
                if (!node_container(instance, out[n].container)) memset(out[n].container, 0, 16);
                n++;  // (also without an id: its name counts against another's)
            }
            CoTaskMemFree(id);
            PropVariantClear(&v);
            IPropertyStore_Release(ps);
        }
        IMMDevice_Release(dev);
    }
    if (all) IMMDeviceCollection_Release(all);
    if (en) IMMDeviceEnumerator_Release(en);
    if (uninit) CoUninitialize();
    return n;
}
#else
static bool pad_container(const char *path, uint8_t out[16]) { (void)path, (void)out; return false; }
static int cards_list(Card *out, int max) { (void)out, (void)max; return 0; }
#endif

// Windows' ids for "no physical device known" (all zero) and "inside the computer" (0000...-FFFF-FFFFFFFFFFFF) say nothing
static bool container_known(const uint8_t id[16]) {
    static const uint8_t none[16], inside[16] = {[8] = 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    return memcmp(id, none, 16) && memcmp(id, inside, 16);
}

// The name of the card in the same physical device, NULL and why if it can't be told
static const char *own_card(SDL_Gamepad *pad, Card *cards, const char **why) {
    uint8_t id[16];
    const char *path = SDL_GetGamepadPath(pad), *name = NULL;
    *why = "the controller's physical device isn't known";
    if (!path || !pad_container(path, id) || !container_known(id)) return NULL;
    int n = cards_list(cards, MAX_CARDS);
    *why = "no sound device in the same physical device";
    for (int i = 0; i < n && !name; i++)
        if (!memcmp(cards[i].container, id, 16) && dualsense_speaker_device_is_controller(cards[i].name)) name = cards[i].name;
    for (int i = 0, same = 0; name && i < n; i++)
        if (!strcmp(cards[i].name, name) && ++same > 1) {
            *why = "two sound devices with the same name";
            return NULL;
        }
    return name;
}

SDL_AudioDeviceID dualsense_device_find(SDL_Gamepad *pad) {
    SDL_AudioDeviceID mine[MAX_CARDS], own = 0;
    int n = 0, count = 0;
    SDL_AudioDeviceID *ids = SDL_GetAudioPlaybackDevices(&n);
    for (int i = 0; ids && i < n && count < MAX_CARDS; i++) {
        SDL_AudioSpec spec;
        if (dualsense_speaker_device_is_controller(SDL_GetAudioDeviceName(ids[i])) &&
            SDL_GetAudioDeviceFormat(ids[i], &spec, NULL) && spec.channels >= 4)
            mine[count++] = ids[i];
    }
    SDL_free(ids);
    if (count < 2) return count ? mine[0] : 0;

    // (asked every 2 s: Windows only when the controller or the cards have changed)
    static SDL_JoystickID last_pad;
    static SDL_AudioDeviceID last_mine[MAX_CARDS], last_own;
    static int last_count;
    SDL_JoystickID who = SDL_GetGamepadID(pad);
    if (last_own && who == last_pad && count == last_count && !memcmp(mine, last_mine, (size_t)count * sizeof *mine))
        return last_own;
    static Card cards[MAX_CARDS];
    const char *why, *name = own_card(pad, cards, &why);
    for (int i = 0; name && i < count && !own; i++) {
        const char *s = SDL_GetAudioDeviceName(mine[i]);
        if (s && !strcmp(s, name)) own = mine[i];
    }
    last_own = own, last_pad = who, last_count = count;
    memcpy(last_mine, mine, (size_t)count * sizeof *mine);
    if (own) return own;
    static bool told;
    if (!told)
        told = true, LOG("[input] DualSense USB audio: %d controllers' sound devices, the first one is used (%s)\n", count,
                         name ? "SDL has none of that name" : why);
    return mine[0];
}
