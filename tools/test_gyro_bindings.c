// Exercise production keyboard mapping without a window, controller or game assets.
#include <assert.h>
#include <stdio.h>
#include "../runtime/hle.h"
#undef HLE_FUNC
#define HLE_FUNC(sym, fn) static void fn(Cpu *c)
#undef RT_ON_RESET
#define RT_ON_RESET(fn) static void fn(void)
#include "../runtime/hle/input.c"
uint64_t quick_drop_action_filter_buttons(uint64_t b) { return b; }
#include "test_pointer_disabled.h"
bool settings_steam_deck(void) { return false; }
Settings g_settings;
static int pitch,roll,yaw;static bool center,captured,paused,apparatus;
void motion_keyboard(int p,int r,int y,bool c){pitch=p;roll=r;yaw=y;center=c;}
void motion_tilt_held(bool h){(void)h;}
bool pc_gyro_keyboard_active(void){return apparatus;}
void pc_gyro_scene_tick(void){}
uint64_t plat_now_ns(void){return 1000000000;}
void plat_accessibility_shortcuts(bool allow) { (void)allow; }
#include "game_sites.h"
GameSites g_site;  // (no game: runtime/hle/bindings.c finds no HUD prompt)
const char *g_game_version;  // (no game: the bow is idle)
uint64_t g_heap_max;
Cpu *kernel_current_cpu(void){abort();}
void vibration_update(SDL_Gamepad *p,bool f,int t){(void)p;(void)f;(void)t;abort();}
void vibration_pad_closed(SDL_Gamepad *p){(void)p;}
bool menu_cursor_free(void){return false;}
void motion_pads(SDL_Gamepad*u,SDL_Gamepad*const*p,int n){(void)u;(void)p;(void)n;}
void motion_pad_removed(SDL_Gamepad*p){(void)p;abort();}
bool motion_pad_pressed(SDL_JoystickID id,uint64_t ns){(void)id;(void)ns;abort();}
bool motion_pads_twins(SDL_JoystickID a,SDL_JoystickID b){(void)a;(void)b;abort();}
bool motion_pad_sensor_only(SDL_Gamepad*p){(void)p;return false;}
SDL_JoystickID motion_sensor_pad(void){return 0;}
void motion_sensor_event(const SDL_Event*e){(void)e;abort();}
void motion_device_sensor_event(const SDL_Event*e){(void)e;abort();}
void motion_mouse(float x,float y){(void)x;(void)y;abort();}
void motion_mouse_yaw(float y){(void)y;abort();}
void motion_script(float a,float b,float c,float d){(void)a;(void)b;(void)c;(void)d;abort();}
void watch_arm(void){abort();}
bool menu_input_captured(void){return captured;}
void equip_set_step(int by) { (void)by; }
bool framepace_menu_ui(void){return paused;}
bool framepace_title_ui(void){return false;}
bool framepace_dialogue_ui(void){return false;}
bool framepace_in_event(void){return false;}
bool ui_scope_up(void) { return false; }
// (the control endpoint and the DSU poll: off here; no controller, so no dual-stick)
bool control_enabled(void){return false;}
bool control_fly_toggle(void){abort();}
void control_fly_wheel(float n){(void)n;abort();}
// (the free camera, hle/freecam.c: off here)
bool freecam_active(void) { return false; }
void freecam_toggle(void) { abort(); }
void freecam_key(int scancode, bool down) { (void)scancode; (void)down; abort(); }
void freecam_pad_buttons(uint32_t buttons) { (void)buttons; }  // (camera path keys: off with the free camera)
void freecam_mouse(float dx, float dy) { (void)dx; (void)dy; abort(); }
void freecam_pad(float lx, float ly, float rx, float ry, float up, float down, bool fast, bool slow) {
    (void)lx; (void)ly; (void)rx; (void)ry; (void)up; (void)down; (void)fast; (void)slow;
}
void control_input_frame(uint64_t f){(void)f;}
void control_input_apply(uint64_t *b,int32_t *lx,int32_t *ly,int32_t *rx,int32_t *ry){(void)b;(void)lx;(void)ly;(void)rx;(void)ry;}
bool motion_has_sensors(void){return false;}
bool motion_turning(void){return false;}
void motion_dualstick(float lx,float ly,float rx,float ry,double dt,bool r){(void)lx;(void)ly;(void)rx;(void)ry;(void)dt;(void)r;abort();}
void motion_poll(void){}
uint64_t renderer_present_count(void){return 0;}
static void clear(void){memset(keys_down,0,sizeof keys_down);memset(mouse_down,0,sizeof mouse_down);}
int main(void){
    bind_reset(BIND_DEV_KEY);win_focused=true;
    keys_down[SDL_SCANCODE_I]=1;recompute_keyboard();assert(key_ry==32767&&pitch==0);
    g_settings.pc_gyro=true;recompute_keyboard();assert(pitch==0&&key_ry==32767);
    apparatus=true;recompute_keyboard();assert(pitch==-1&&key_ry==0);  // (up: negative pitch)
    apparatus=false;recompute_keyboard();assert(pitch==0&&key_ry==32767);
    apparatus=true;
    clear();keys_down[SDL_SCANCODE_K]=1;recompute_keyboard();assert(pitch==1);
    clear();keys_down[SDL_SCANCODE_U]=1;recompute_keyboard();assert(yaw==-1);
    clear();keys_down[SDL_SCANCODE_O]=1;recompute_keyboard();assert(yaw==1&&!center);
    clear();keys_down[SDL_SCANCODE_P]=1;recompute_keyboard();assert(center&&yaw==0);
    // Real saved bindings, including mouse buttons, replace rather than supplement the defaults.
    assert(bind_settings_load("bind_key_gyro_up","H"));
    clear();keys_down[SDL_SCANCODE_I]=1;recompute_keyboard();assert(pitch==0&&key_ry==32767);
    clear();keys_down[SDL_SCANCODE_H]=1;recompute_keyboard();assert(pitch==-1);
    g_settings.pc_gyro=false;recompute_keyboard();assert(pitch==0&&!center);
    g_settings.pc_gyro=true;captured=true;recompute_keyboard();assert(!pitch);
    captured=false;paused=true;recompute_keyboard();assert(!pitch);
    paused=false;win_focused=false;recompute_keyboard();assert(!pitch);
    win_focused=true;
    bind_settings_load("bind_key_gyro_up","Mouse Back");clear();mouse_down[SDL_BUTTON_X1]=1;
    recompute_keyboard();assert(pitch==-1);
    puts("PASS: gyro defaults, pitch direction, U/O/P, remapping, camera ownership, disabling, pause/capture/focus and mouse bindings");
}

void photo_pad(uint32_t buttons) { (void)buttons; }
uint64_t quick_replace_buttons(uint64_t b) { return b; }
void tilinkbeats_input(uint64_t *b, int32_t *rx, int32_t *ry, bool p, uint64_t r, uint64_t l, uint64_t rt) { (void)b, (void)rx, (void)ry, (void)p, (void)r, (void)l, (void)rt; }
bool tilinkbeats_wheel(float notches) { (void)notches; return false; }
bool tilinkbeats_key(int key) { (void)key; return false; }
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}
