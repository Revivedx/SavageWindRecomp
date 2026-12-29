// Native menu pointer input. The specialized map/shortcut adapters target BOTW 1.9.0.
// All guest pointers are accessed on the game thread. SDL runs on the window thread.
#include <stdatomic.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "pc_cursor.h"
#include "durability_view.h"
#include "ui/quick_inventory_layout.h"
#include "pc_cursor_math.h"
#include "map_strip.h"
#include "game_sites.h"
#include "framepace.h"
#include "hle.h"
#include "nvn/output_scale.h"
#include "nvn/hud_scale.h"
#include "services/formats.h"
#include "settings.h"

static _Atomic bool active, focused = true;
static _Atomic bool dialogue_active;
static _Atomic bool item_message_active,preview_available;
static _Atomic uint64_t item_confirm_until;
static _Atomic uint64_t quantity_until;
static _Atomic int quantity_value,quantity_max,quantity_request=-1;
static _Atomic bool quantity_edit,quantity_replace;
static uint64_t quantity_screen;
static uint64_t shop_screen;
static uint64_t game_over_screen;  // the one screen that owns the pointer: Game Over, or a quit window over it or a menu
static uint64_t dlc_screen,dlc_frame=UINT64_MAX;
static float dlc_drag;
static uint64_t quest_scroll_frame=UINT64_MAX;
static _Atomic uint64_t dlc_back_until;
static bool ptr(uint64_t p);
static bool preview_defaults_saved;
static float preview_defaults[2];
static int quantity_hold;
static uint64_t quantity_repeat_at;
static uint64_t sound_hover_key,sound_hover_until;
static void pointer_sound(Cpu *c,uint64_t screen,const char *cue);
static void pointer_hover_sound(Cpu *c,uint64_t screen,uint64_t key);

static _Atomic uint64_t position;
static _Atomic bool position_inside;
static _Atomic uint64_t press_position;  // where the left button last went down
static _Atomic unsigned presses, releases;
static _Atomic bool held;
static bool right_back_held; // window thread: release must clear Back even after the menu closes
static float point[2];
static bool frame_press, frame_release, frame_held;
static unsigned last_press, last_release;
static uint64_t next_log;
static bool click_pending;
static uint64_t click_deadline;
static uint64_t click_screen,click_settle;  // the screen of the last click, and up to when its hover stays on the clicked item
static uint64_t injected_manager;
static uint32_t saved_action;
static _Atomic int wheel;
static uint64_t hover_control,hover_screen,hover_node;
static void hover_leave(void){hover_control=hover_screen=hover_node=0;}
static uint64_t options_screen_active,options_rows_active;
static bool options_scroll_valid;
static float options_scroll;
static bool options_keyboard;
static float options_keyboard_point[2];
static _Atomic bool pointer_keyboard_input;
static _Atomic bool pointer_gamepad_input;
static _Atomic uint64_t pointer_mouse_events;
static uint64_t options_keyboard_mouse_events;
static bool options_page_pending;
static _Atomic bool quick_wheel_only;
// The quick menus with the mouse (#1564): a clear move to the side chooses the next item, as the right stick does with the
// pointer off. A wheel notch comes first: what the mouse moves with it, just after it, while the menu opens or up and down
// changes nothing (#344).
#define QUICK_STEP 300.f  // mouse counts for an item at sensitivity 1
#define QUICK_REST_NS 300000000ull
#define QUICK_REPEAT_NS 100000000ull  // at most an item each: a fast flick doesn't run through the list
static _Atomic int64_t quick_dx,quick_dy;  // 1/1000 count, since the last item (window thread adds, game thread takes)
static _Atomic uint64_t quick_moved_at,quick_rest_until;
static void quick_rest(uint64_t ns){quick_dx=quick_dy=0;quick_rest_until=plat_now_ns()+ns;}
static void quick_motion(float dx,float dy) {
    uint64_t now=plat_now_ns();
    if(now<quick_rest_until)return;
    if(now-quick_moved_at>QUICK_REST_NS)quick_dx=quick_dy=0;  // (small moves with a pause between them don't add up)
    quick_moved_at=now;quick_dx+=llround(dx*1000);quick_dy+=llround(dy*1000);
}
static int quick_step(void) {  // 1: an item to the right, -1: to the left
    double step=1000.*QUICK_STEP/(g_settings.mouse_sens>.05f?g_settings.mouse_sens:.05f);
    int64_t dx=quick_dx,dy=quick_dy;
    if(llabs(dy)>=step&&llabs(dy)>llabs(dx)){quick_dx=quick_dy=0;return 0;}
    if(llabs(dx)<step)return 0;
    quick_rest(QUICK_REPEAT_NS);  // (from zero, so that the way back is not longer)
    return dx>0?1:-1;
}
static _Atomic uint64_t confirm_until, hover_until, hover_rect[2], motion_at;
static _Atomic uint64_t guide_until;  // a clicked button prompt holds its button until then (pause_guides)
static _Atomic unsigned guide_bit;
// The inventory's Rotate mode, told by its own Back prompt (Pa_RotateGuide_00) being shown: a left-button drag turns Link
static uint64_t rotate_info,rotate_group;
static _Atomic bool rotate_mode;
static bool pane_shown(uint64_t pane);
extern void input_pc_rotate_motion(float dx,float dy);
static bool map_down, map_dragged;
static float map_origin[2],map_last[2];
static bool map_anchor_active,map_picker_seen;
static float map_anchor[2];
static uint64_t map_anchor_deadline;
static _Atomic bool map_canvas_active;
static uint64_t map_nav_ns,map_snap_button;
static bool map_view_valid;
static float map_view_center[2];
static float map_sent_world[2];
static bool map_sent_valid,map_native_snapped;
static bool map_zooming;
// A wheel zoom is anchored on the map point under the pointer: that world point stays under the pointer while the game animates the zoom.
#define ZOOM_EASE_RATE 9.f  // per second: how fast a wheel zoom approaches the game's zoom for the level
static bool map_zoom_anchored;
static float map_zoom_world[2],map_zoom_point[2],map_zoom_translation[2],map_zoom_scale,map_zoom_goal,map_zoom_written,map_zoom_rate,map_zoom_rate_trend;
static bool map_zoom_have_step,map_zoom_rate_valid;
static uint64_t map_select_until;
static uint64_t special_frame=UINT64_MAX;
static uint64_t sampled_frame=UINT64_MAX;
static _Atomic int window_width,window_height;
static bool gesture_down,gesture_dragged;
static float gesture_start[2],gesture_last[2],gesture_delta[2];
static void sample_pointer(void);
static void inventory_pointer(Cpu *c);
static void dlc_pointer(Cpu *c);
static uint64_t pane_named(uint64_t pane,const char *name,unsigned depth,unsigned *budget);
static bool beast_pointer(Cpu *c);
static uint64_t beast_frame=UINT64_MAX;
static bool beast_rotating;
static int beast_hover=-1;
static bool pointer_test(void) { return getenv("SAVAGEWIND_PC_POINTER_SCRIPT") != NULL; }

static bool enabled(void) {
    return g_settings.pc_cursor && settings_kbm_allowed();
}
bool pc_cursor_enabled(void) { return enabled(); }
extern bool menu_cursor_free(void);
// Savage Wind's own menu, console or size list over a game menu has the mouse: the game's buttons below it lit up and
// sounded as the pointer passed over them (#1710).
extern bool menu_input_captured(void);
bool pc_cursor_active(void) {
    return enabled() && active && (focused || pointer_test()) && !menu_cursor_free() && !menu_input_captured();
}
bool pc_cursor_preview_active(void) { return pc_cursor_active()&&preview_available; }
bool pc_cursor_map_navigation(void) { return pc_cursor_active() && map_canvas_active && !pointer_gamepad_input; }
// (not with the interactive map's strip open: D-pad Left chooses there. A click on the sensor's own prompt still opens it)
bool pc_cursor_sensor_active(void) { return pc_cursor_map_navigation() && !map_strip_live(); }
// (the quick menu is open and drops the clicks: runtime/hle/input.c quick_click_prompt)
bool pc_cursor_quick_menu(void) { return pc_cursor_active() && quick_wheel_only; }
bool pc_cursor_hide_system(void) {
    return (pc_cursor_active()&&quick_wheel_only)||
        (position_inside&&((pc_cursor_map_navigation()&&map_strip_over()<0)||(pc_cursor_active()&&pointer_keyboard_input)));
}
static void map_release_to_controller(void) {
    map_down=map_dragged=false;map_anchor_active=map_picker_seen=map_zoom_anchored=false;
    map_canvas_active=map_view_valid=map_sent_valid=map_native_snapped=false;
    map_nav_ns=map_select_until=0;map_snap_button=0;map_zooming=false;map_zoom_anchored=false;
    click_pending=false;
}

void pc_cursor_frame(void) {
    // Invalidate cached mouse state even when the pointer is outside the
    // window and the native manager hook has no reason to run this frame.
    if(pointer_gamepad_input)map_release_to_controller();
    uint64_t game_over_modal=0;
    bool dialogue=false,item_message=false,preview=false,quick=false;shop_screen=game_over_screen=dlc_screen=0;
    if(g_site.screen_mgr) {
        uint64_t mgr=LD64(g_site.screen_mgr),arr=mgr?LD64(mgr+0x30):0;
        unsigned count=mgr?LD32(mgr+0x28):0;
        // MessageDialog owns both NPC text and responses. Screen indices are
        // not stable identifiers (AkashNum is the spirit-orb counter).
        if(arr)for(unsigned i=0;i<count&&i<256;i++) {
            uint64_t text=LD64(arr+8*i);
            if(!text)continue;
            if(i==0x2d&&g_site.pause_state&&LD32(g_site.pause_state)==4&&LD64(text)==0x7001cf51d8ull)quick=true;
            if(LD8(text+0xfe)!=2)continue;
            if(i==0x3f&&LD64(text)==0x7001ced520ull)dlc_screen=text;
            if(i==0x30&&LD64(text)==0x7001cef0a8ull)game_over_screen=text;
            if(i==0x39&&LD64(text)==0x7001cfffe0ull)game_over_modal=text;
            if(LD64(text)==0x7001d4ed48ull) {
                dialogue=true;
            }
            // New-item descriptions use Confirm without registered button nodes.
            if(LD64(text)==0x7001cf5e78ull)item_message=true;
            if(i==0x2e&&LD64(text)==0x7001cf9ad8ull&&g_site.pause_state&&
               LD32(g_site.pause_state)==2&&LD32(text+0x3a48)==0)preview=true;
            if(i>=0x30&&i<=0x3a)preview=false;
            uint64_t name=LD64(text+0xd0);
            if(name>=GUEST_LO&&name<GUEST_HI-32&&!strncmp((char*)(uintptr_t)name,"ShopBtnList",11))shop_screen=text;
        }
        rotate_mode=enabled()&&arr&&count>0x2f&&g_site.pause_state&&LD32(g_site.pause_state)==2&&ptr(rotate_info)&&
            LD64(arr+8*0x2f)==rotate_info&&LD8(rotate_info+0xfe)==2&&ptr(rotate_group)&&
            !strncmp((char*)(uintptr_t)(rotate_group+0xb8),"N_InOut_00",11)&&pane_shown(rotate_group);
    }
    // Quit opens a native SystemWindow over Game Over. Only its buttons
    // own pointer input until it closes; then focus returns to Continue/Quit.
    if(game_over_screen&&game_over_modal)game_over_screen=game_over_modal;
    // Savage Wind's own quit question (Options or the title menu: runtime/ui/game_options.mm) is the same window over
    // a screen whose input is off meanwhile, so it alone owns the pointer too (#360).
    extern int rt_quit_dialog_back(void);
    if(!game_over_screen&&game_over_modal&&rt_quit_dialog_back())game_over_screen=game_over_modal;
    if(preview_defaults_saved) {
        uint64_t m=LD64(g_site.screen_mgr),a=ptr(m)?LD64(m+0x30):0;
        uint64_t inv=ptr(a)?LD64(a+8*0x2e):0;
        if(!enabled()||!g_site.pause_state||LD32(g_site.pause_state)!=2||!ptr(inv)||LD32(inv+0x3a48)!=0) {
            memcpy((void*)(uintptr_t)0x7001e15fa8ull,preview_defaults,sizeof preview_defaults);
            preview_defaults_saved=false;
        }
    }
    // The same MessageDialog shows lines spoken during play (Revali in Vah Medoh's fight, #486): the camera still takes
    // the stick there, and the mouse stays the camera's. A conversation's camera doesn't read it.
    extern bool input_cam_live(void);
    static bool spoken_logged;
    if(dialogue&&input_cam_live()) {
        if(!spoken_logged)LOG("[pc-pointer] message box over play: the mouse stays the camera's\n");
        spoken_logged=true;dialogue=false;
    } else if(!dialogue)spoken_logged=false;
    if(dialogue_active&&!dialogue) {
        confirm_until=0;
    }
    dialogue_active=dialogue;
    item_message_active=item_message&&!game_over_screen;
    if(!item_message_active||!enabled()||!focused)item_confirm_until=0;
    preview_available=preview&&!game_over_screen;
    if(game_over_screen){dialogue_active=false;shop_screen=0;}
    bool ui = game_over_screen || dlc_screen || item_message_active || (g_site.pause_state &&
        (dialogue || shop_screen || framepace_menu_ui() || framepace_title_ui() || *(uint32_t *)(uintptr_t)g_site.pause_state == 4));
    active = enabled() && ui;
    if(quick&&!quick_wheel_only)quick_rest(QUICK_REST_NS/2);
    quick_wheel_only=enabled()&&quick;
    if(quick_wheel_only){hover_leave();hover_until=0;click_pending=false;held=false;gesture_down=gesture_dragged=false;}
    if(!pc_cursor_active()){
        hover_leave();
        options_scroll_valid=false;options_screen_active=options_rows_active=0;
        map_canvas_active=false;map_nav_ns=0;map_view_valid=false;
        held=false;last_press=presses;last_release=releases;wheel=0;click_pending=false;
        gesture_down=map_down=false;map_anchor_active=map_picker_seen=map_zoom_anchored=false;
    }
    if(getenv("SAVAGEWIND_PC_DUMP_UI")&&ui) {
        static uint8_t seen[256];
        uint64_t mgr=LD64(g_site.screen_mgr);
        unsigned pause=LD32(g_site.pause_state),mask=pause==4?4:pause==2?2:1;
        if(mgr)for(unsigned id=0;id<LD32(mgr+0x28)&&id<256;id++) {
            uint64_t arr=LD64(mgr+0x30),s=arr?LD64(arr+8*id):0;
            if(!s||LD8(s+0xfe)!=2||(seen[id]&mask))continue;
            seen[id]|=mask;
            uint64_t vt=LD64(s);
            LOG("[pc-screen] pause %u id %x object %llx vtable %llx update %llx button %llx\n",pause,id,s,vt,LD64(vt+0xf8),LD64(vt+0x190));
            for(unsigned off=0x40;off<0xd0;off+=8) {
                uint64_t p=LD64(s+off);
                if(p<MAIN_BASE+0x1000000||p>=g_site.main_data)continue;
                unsigned n=0;while(n<64&&LD8(p+n)>=32&&LD8(p+n)<127)n++;
                if(n&&n<64&&LD8(p+n)==0)LOG("[pc-screen-name] +%x %.64s\n",off,(char*)p);
            }
        }
    }
    const char *spec = getenv("SAVAGEWIND_PC_POINTER_SCRIPT");
    if (spec) {
        extern uint64_t renderer_present_count(void);
        uint64_t f = framepace_script_frame(renderer_present_count());
        char buf[2048]; snprintf(buf, sizeof buf, "%s", spec);
        char *save = NULL;
        static unsigned long last_event, released_event;
        unsigned long event=0,next_event=0;unsigned action=0,next_action=0;float from[2]={0},to[2]={0};
        for (char *s = strtok_r(buf, ",", &save); s; s = strtok_r(NULL, ",", &save)) {
            unsigned long at; float x,y; unsigned click=0;
            if (sscanf(s,"%lu:%f/%f:%u",&at,&x,&y,&click) >= 3 && f >= at) {
                point[0]=x; point[1]=y;event=at;action=click;from[0]=x;from[1]=y;
            } else if(at>f) {
                next_event=at;next_action=click;to[0]=x;to[1]=y;break;
            }
        }
        if(next_event>event&&(next_action==6||next_action==7)) {
            float t=(float)(f-event)/(next_event-event);
            point[0]=from[0]+(to[0]-from[0])*t;point[1]=from[1]+(to[1]-from[1])*t;
        }
        bool fresh=event&&last_event!=event;
        bool down=fresh&&(action==1||action==2);
        bool up=(fresh&&action==3)||(action==1&&f>=event+6&&released_event!=event);
        held=action==2||action==6||(action==1&&f<event+6);
        if(down)presses++;
        if(up){releases++;released_event=event;}
        if(fresh) {
            if(action==4)wheel++;
            if(action==5)wheel--;
            motion_at=plat_now_ns();last_event=event;
        }
    }
}

// Consume the SDL edges at the UI update, not at VFR updates which may run several times before the UI.
static void sample_pointer(void) {
    extern uint64_t renderer_present_count(void);
    uint64_t f=renderer_present_count();
    if(sampled_frame==f)return;
    sampled_frame=f;
    if(!pointer_test()) {
        uint64_t p=position;uint32_t xy[2]={(uint32_t)p,(uint32_t)(p>>32)};memcpy(point,xy,sizeof point);
    }
    unsigned a=presses,b=releases;
    frame_press=a!=last_press;frame_release=b!=last_release;frame_held=held;
    last_press=a;last_release=b;
    gesture_delta[0]=gesture_delta[1]=0;
    if(frame_press){gesture_down=true;gesture_dragged=false;memcpy(gesture_start,point,8);memcpy(gesture_last,point,8);}
    if(gesture_down) {
        if(hypotf(point[0]-gesture_start[0],point[1]-gesture_start[1])>6)gesture_dragged=true;
        gesture_delta[0]=point[0]-gesture_last[0];gesture_delta[1]=point[1]-gesture_last[1];
        memcpy(gesture_last,point,8);
    }
    if(frame_release) {
        if(gesture_down&&!gesture_dragged){click_pending=true;click_deadline=plat_now_ns()+100000000;}
        gesture_down=false;
    }
    if(!pc_cursor_active()||plat_now_ns()>click_deadline)click_pending=false;
    // A click is for what was under the pointer when the button went down. The game's UI looks at the mouse once a frame,
    // and a hand still moving had the pointer over the next item by then: that one was selected (#1947).
    if(click_pending&&!pointer_test()) {
        uint64_t p=press_position;uint32_t xy[2]={(uint32_t)p,(uint32_t)(p>>32)};memcpy(point,xy,sizeof point);
    }
}

static void window_position(float x,float y) {
    if(window_width<=0||window_height<=0)return;
    float p[2];position_inside=pc_cursor_to_layout(window_width,window_height,x,y,output_ui_extra_y(),p);
    uint32_t xy[2];memcpy(xy,p,8);position=(uint64_t)xy[0]|(uint64_t)xy[1]<<32;
}

#define STRIP_LOW_Y 352
static void pointer_place(float out[2]) {
    uint64_t p=position;uint32_t xy[2]={(uint32_t)p,(uint32_t)(p>>32)};memcpy(out,xy,sizeof xy);
}

void pc_cursor_window(SDL_Window *w) {
    extern void input_mouse_position(float *x, float *y);
    if(!w)return;
    if(!enabled()){SDL_SetWindowMouseRect(w,NULL);return;}
    int width, height;
    float x, y;
    SDL_GetWindowSize(w, &width, &height);
    window_width=width;window_height=height;
    float extra_y=output_map_extra_y();
    if(pc_cursor_map_navigation()&&focused) {
        float scale=pc_cursor_layout_scale(width,height,extra_y);
        // In the taller map let the pointer reach the relocated footer as well as the canvas.
        float half_y=extra_y>0?360+extra_y:280;
        float low_y=map_strip_up()?fmaxf(half_y,STRIP_LOW_Y):half_y;  // (down to the interactive map's prompt)
        SDL_Rect rect={(int)(width*.5f-632*scale),(int)(height*.5f-half_y*scale),(int)(1264*scale),(int)((half_y+low_y)*scale)};
        const SDL_Rect *old=SDL_GetWindowMouseRect(w);
        if(!old||memcmp(old,&rect,sizeof rect))SDL_SetWindowMouseRect(w,&rect);
    } else if(SDL_GetWindowMouseRect(w))SDL_SetWindowMouseRect(w,NULL);
    input_mouse_position(&x, &y);
    if (width <= 0 || height <= 0) return;
    // eui HitTest uses layout space, centered, Y up. Full pause screens use a fitted 16:9 view.
    float p[2];
    position_inside=pc_cursor_to_layout(width,height,x,y,output_ui_extra_y(),p);
    uint32_t xy[2]; memcpy(xy, p, sizeof xy);
    position = (uint64_t)xy[0] | (uint64_t)xy[1] << 32;
}

bool pc_cursor_event(const SDL_Event *e) {
    extern void input_pc_escape(bool down);
    if (e->type == SDL_EVENT_WINDOW_FOCUS_LOST) {
        focused = false; held = false; releases++;
        map_strip_drop();
        item_confirm_until=0;
        if(right_back_held){input_pc_escape(false);right_back_held=false;}
    }
    if (e->type == SDL_EVENT_WINDOW_FOCUS_GAINED) focused = true;
    if(e->type==SDL_EVENT_MOUSE_BUTTON_UP&&e->button.button==SDL_BUTTON_RIGHT&&right_back_held) {
        input_pc_escape(false);right_back_held=false;return true;
    }
    // Remember real controller activity even before a menu opens: the button
    // which opens the map must not start it under a stationary mouse's control.
    bool pad_input=e->type==SDL_EVENT_GAMEPAD_BUTTON_DOWN;
    if(e->type==SDL_EVENT_GAMEPAD_AXIS_MOTION&&e->gaxis.axis<=SDL_GAMEPAD_AXIS_RIGHTY) {
        float deadzone=g_settings.stick_deadzone[e->gaxis.axis>=SDL_GAMEPAD_AXIS_RIGHTX];
        int threshold=(int)(32767*fmaxf(.12f,deadzone));
        pad_input=abs(e->gaxis.value)>threshold;
    }
    if(pad_input) {
        pointer_gamepad_input=pointer_keyboard_input=true;
        hover_until=confirm_until=guide_until=0;wheel=0;held=false;releases++;
        quantity_edit=false;
    } else if(e->type==SDL_EVENT_KEY_DOWN||e->type==SDL_EVENT_MOUSE_BUTTON_DOWN||
              e->type==SDL_EVENT_MOUSE_WHEEL||
              (e->type==SDL_EVENT_MOUSE_MOTION&&(e->motion.xrel!=0||e->motion.yrel!=0))) {
        pointer_gamepad_input=false;
    }
    if (!enabled()) return false;
    if (!pc_cursor_active()) return false;
    // The quick selector has no absolute pointer target. Its clicks are ignored and movement
    // only counts sideways; the wheel and the native keyboard/controller paths stay live.
    if(quick_wheel_only&&e->type==SDL_EVENT_MOUSE_MOTION)quick_motion(e->motion.xrel,e->motion.yrel);
    if(quick_wheel_only&&(e->type==SDL_EVENT_MOUSE_MOTION||
       ((e->type==SDL_EVENT_MOUSE_BUTTON_DOWN||e->type==SDL_EVENT_MOUSE_BUTTON_UP)&&
        (e->button.button==SDL_BUTTON_LEFT||e->button.button==SDL_BUTTON_RIGHT))))return true;
    if(quantity_edit&&plat_now_ns()<quantity_until&&(e->type==SDL_EVENT_KEY_DOWN||e->type==SDL_EVENT_KEY_UP)) {
        if(e->type==SDL_EVENT_KEY_UP)return true;
        SDL_Scancode sc=e->key.scancode;int digit=-1;
        if(sc>=SDL_SCANCODE_1&&sc<=SDL_SCANCODE_9)digit=sc-SDL_SCANCODE_1+1;
        if(sc==SDL_SCANCODE_0||sc==SDL_SCANCODE_KP_0)digit=0;
        if(sc>=SDL_SCANCODE_KP_1&&sc<=SDL_SCANCODE_KP_9)digit=sc-SDL_SCANCODE_KP_1+1;
        int value=quantity_value;
        if(digit>=0){value=(quantity_replace?0:value)*10+digit;quantity_replace=false;}
        else if(sc==SDL_SCANCODE_BACKSPACE){value/=10;quantity_replace=false;}
        else if(sc==SDL_SCANCODE_RETURN||sc==SDL_SCANCODE_KP_ENTER||sc==SDL_SCANCODE_ESCAPE){quantity_edit=false;return true;}
        else return true;
        if(value>quantity_max)value=quantity_max;
        if(value<1)value=1;
        quantity_value=value;quantity_request=value;return true;
    }
    // Native Options captures game buttons, so input_buttons_now() may be
    // zero even while a navigation key is down. Track the real SDL source.
    // (not a held key's repeats: Tab held since it opened the menu hid the pointer again at each one, and the moving
    // mouse showed it, over and over, #1691)
    if((e->type==SDL_EVENT_KEY_DOWN&&!e->key.repeat)||pad_input) {
        pointer_keyboard_input=true;hover_until=0;
    }
    if((e->type==SDL_EVENT_MOUSE_MOTION&&(e->motion.xrel!=0||e->motion.yrel!=0))||
       e->type==SDL_EVENT_MOUSE_WHEEL||e->type==SDL_EVENT_MOUSE_BUTTON_DOWN) {
        pointer_keyboard_input=false;pointer_mouse_events++;
    }
    if (e->type == SDL_EVENT_MOUSE_MOTION) {
        if(rotate_mode&&held)input_pc_rotate_motion(e->motion.xrel,e->motion.yrel);
        window_position(e->motion.x,e->motion.y);motion_at=plat_now_ns();
        if(!held){float p[2];pointer_place(p);map_strip_pointer(p[0],p[1]);}  // (a drag of the map stays one over the strip)
        return true;
    }
    if (e->type == SDL_EVENT_MOUSE_WHEEL) {
        wheel+=(e->wheel.y>0)-(e->wheel.y<0); motion_at=plat_now_ns();return true;
    }
    if ((e->type == SDL_EVENT_MOUSE_BUTTON_DOWN || e->type == SDL_EVENT_MOUSE_BUTTON_UP) &&
        e->button.button == SDL_BUTTON_RIGHT) {
        right_back_held=e->type==SDL_EVENT_MOUSE_BUTTON_DOWN;
        input_pc_escape(e->type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        return true;
    }
    if ((e->type == SDL_EVENT_MOUSE_BUTTON_DOWN || e->type == SDL_EVENT_MOUSE_BUTTON_UP) &&
        e->button.button == SDL_BUTTON_LEFT) {
        window_position(e->button.x,e->button.y);
        {   // the interactive map's icons and prompt: the map under them gets neither the press nor the release
            float p[2];pointer_place(p);
            if(map_strip_click(e->type==SDL_EVENT_MOUSE_BUTTON_DOWN,p[0],p[1])){motion_at=plat_now_ns();return true;}
        }
        held = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        motion_at=plat_now_ns();
        if(item_message_active) {
            // One short native A pulse per press; no synthetic hover or held
            // confirmation can leak into gameplay after this popup closes.
            if(held)item_confirm_until=plat_now_ns()+50000000;
            return true;
        }
        if (held) { press_position = position; presses++; } else releases++;
        return true;
    }
    return false;
}

// Entry hook, before the original prologue: preserve the game's group and provide its native pointer arguments.
void rt_pc_button_group(Cpu *c) {
    if (!pc_cursor_active()) return;
    if(quick_wheel_only)return;
    sample_pointer();
    if(dlc_screen){dlc_pointer(c);return;}
    if(beast_pointer(c))return;
    inventory_pointer(c);
    extern uint64_t renderer_present_count(void);
    if (getenv("SAVAGEWIND_PC_DUMP_UI") && renderer_present_count() >= 180) {
        static uint64_t seen[512]; static unsigned ns;
        uint64_t group=c->x[0]; unsigned i=0;
        while(i<ns && seen[i]!=group)i++;
        if(i==ns && ns<512) {
            seen[ns++]=group;
            uint64_t mgr=LD64(g_site.screen_mgr),screen=0;unsigned id=0;
            if(mgr) for(id=0;id<LD32(mgr+0x28)&&id<256;id++) {
                uint64_t a=LD64(mgr+0x30);screen=a?LD64(a+8*id):0;
                if(screen && LD64(screen+0x38)==group)break;
            }
            LOG("[pc-ui] group %llx screen %llx id %x flags %x\n",group,screen,id,LD32(group+0x38));
            uint64_t head=group+8,node=LD64(head);
            for(unsigned b=0;node!=head && node>=GUEST_LO+8 && node<GUEST_HI && b<256;b++) {
                uint64_t button=node-8,pane=LD64(button+0x58),cur=LD64(button+0x60);
                LOG("[pc-ui] button %llx flags %x hit %llx cursor %llx",button,LD16(button+0x3a),pane,cur);
                if(pane>=GUEST_LO && pane<GUEST_HI)LOG(" hit-rect %.1f %.1f size %.1f %.1f",*(float*)(pane+0x7c),*(float*)(pane+0x8c),*(float*)(pane+0x50),*(float*)(pane+0x54));
                if(cur>=GUEST_LO && cur<GUEST_HI)LOG(" cursor-rect %.1f %.1f size %.1f %.1f",*(float*)(cur+0x7c),*(float*)(cur+0x8c),*(float*)(cur+0x50),*(float*)(cur+0x54));
                LOG("\n");node=LD64(node);
            }
        }
    }
    // ButtonGroup's old hit areas are tiny markers in several menus; selection is handled at BoxCursorMgr below.
    if (getenv("SAVAGEWIND_PC_CURSOR_LOG") && (frame_press || plat_now_ns() >= next_log)) {
        next_log = plat_now_ns() + 2000000000;
        LOG("[pc-cursor] group %llx point %.1f %.1f press %d held %d release %d hover %llx\n",
            (unsigned long long)c->x[0], point[0], point[1], frame_press, frame_held, frame_release,
            *(unsigned long long *)(uintptr_t)(c->x[0] + 0x28));
    }
}

static uint64_t call(Cpu *c, uint64_t fn, uint64_t x0, uint64_t x1, uint64_t x2) {
    Cpu saved=*c;
    c->x[0]=x0;c->x[1]=x1;c->x[2]=x2;
    guest_call(c,fn);
    uint64_t result=c->x[0];
    cpu_put_back(c,&saved);
    return result;
}
static bool ptr(uint64_t p) { return p>=GUEST_LO && p<GUEST_HI-0x100; }
static void pointer_sound(Cpu *c,uint64_t screen,const char *cue) {
    uint64_t ref=ptr(screen)?LD64(screen+0xf0):0,emitter=ptr(ref)?LD64(ref+8):0;
    if(!ptr(emitter)||!ptr(LD64(emitter+0x30)))return;
    uint64_t handle[2]={0,0};
    // One-shot cues are owned by the native sound manager. This handle is
    // non-owning; stopping it here would cut the sound off immediately.
    call(c,0x7000f50e80,emitter,(uintptr_t)cue,(uintptr_t)handle);
}
static void pointer_hover_sound(Cpu *c,uint64_t screen,uint64_t key) {
    uint64_t now=plat_now_ns();
    if(sound_hover_key!=key||now>sound_hover_until)pointer_sound(c,screen,"mc_CursorMove");
    sound_hover_key=key;sound_hover_until=now+100000000;
}


int rt_pc_map_focus(Cpu *c, int position) {
    if(!pc_cursor_map_navigation() || map_zooming || plat_now_ns()<map_select_until)return 0;
    // Preserve the native marker candidate for magnetic targeting, but leave the
    // viewport alone. Explicit selection and zoom still use the original helper.
    if(position) {
        uint64_t data=c->x[0],p=c->x[1];
        call(c,0x7000d8c780,data,p,0);
        call(c,0x7000d8c6bc,data,p,0);
    }
    return 1;
}

extern int rt_opt_pointer_kind(uint64_t row);
extern int rt_opt_two_column(uint64_t row);
extern void rt_opt_two_pointer(uint64_t row,unsigned kind);
extern void rt_opt_wheel_scrolled(void);
static void options_click(Cpu *c,uint64_t screen,uint64_t row,unsigned kind,const float box[4]);
static bool options_box(uint64_t pane,float box[4]) {
    if(!ptr(pane))return false;
    float w=*(float*)(pane+0x50),h=*(float*)(pane+0x54);
    float x=*(float*)(pane+0x7c),y=*(float*)(pane+0x8c);
    float hw=(fabsf(*(float*)(pane+0x70))*w+fabsf(*(float*)(pane+0x74))*h)*.5f;
    float hh=(fabsf(*(float*)(pane+0x80))*w+fabsf(*(float*)(pane+0x84))*h)*.5f;
    box[0]=x-hw;box[1]=y-hh;box[2]=x+hw;box[3]=y+hh;
    return isfinite(x)&&isfinite(y)&&isfinite(hw)&&isfinite(hh)&&hw>0&&hh>0;
}
// Navigation keys own focus until the pointer moves again. A stationary mouse
// must not pull keyboard/controller selection back to its previous hover row.
static bool options_mouse_owns_focus(bool wheel_input) {
    extern uint64_t input_buttons_now(void);
    if(pointer_keyboard_input||(input_buttons_now()&((15ull<<12)|(15ull<<16)))) {
        options_keyboard=true;options_keyboard_mouse_events=pointer_mouse_events;memcpy(options_keyboard_point,point,sizeof(point));
        options_scroll_valid=false;hover_until=0;return false;
    }
    if(options_keyboard) {
        if(options_keyboard_mouse_events==pointer_mouse_events&&!wheel_input&&!click_pending&&fabsf(point[0]-options_keyboard_point[0])<.5f&&fabsf(point[1]-options_keyboard_point[1])<.5f)return false;
        options_keyboard=false;
    }
    return true;
}
static uint64_t options_row_at(uint64_t screen,float box[4],unsigned *kind_out) {
    if((!position_inside&&!pointer_test())||point[1]<-260||point[1]>230)return 0;
    uint64_t rows=LD64(screen+0x36b8);unsigned count=LD32(screen+0x36b0);
    if(!ptr(rows)||!count||count>64)return 0;
    for(unsigned i=0;i<count;i++) {
        uint64_t row=LD64(rows+i*8);if(!ptr(row))continue;
        int kind=rt_opt_pointer_kind(row);if(kind<0||kind>2)continue;
        if(rt_opt_two_column(row)>=0) {
            for(unsigned cell=1;cell<=2;cell++) {
                uint64_t button=LD64(row+(cell==1?0x20:0x28));
                if(!ptr(button)||!options_box(LD64(button+0x60),box))continue;
                if(point[0]>=box[0]&&point[0]<=box[2]&&point[1]>=box[1]&&point[1]<=box[3]) {*kind_out=cell;return row;}
            }
            continue;
        }
        uint64_t button=LD64(row+(kind==0?0x18:kind==1?0x20:0x28));
        if(!ptr(button)||!options_box(LD64(button+0x60),box))continue;
        if(point[0]>=-280&&point[0]<=box[2]&&point[1]>=box[1]&&point[1]<=box[3]) {*kind_out=(unsigned)kind;return row;}
    }
    return 0;
}
static void options_focus(Cpu *c,uint64_t screen,uint64_t row,unsigned kind);
// Options owns a native scroll view. Wheel input changes its view offset;
// it never synthesizes d-pad presses or walks the selection through rows.
void pc_cursor_options_page_changed(void) {
    // A page rebuild can reuse the exact same screen and row-array addresses.
    // Do not carry the previous page's locked offset into the rebuilt list.
    options_page_pending=true;options_scroll_valid=false;
    options_screen_active=options_rows_active=0;
}
void pc_cursor_options_tick(uint64_t screen) {
    if(!pc_cursor_active()||!ptr(screen)||LD8(screen+0xfe)!=2||g_site.opt_screen_rows!=0x36b0)return;
    sample_pointer();
    // Options uses one native highlight for both input methods, never a second overlay.
    hover_until=0;
    uint64_t rows=LD64(screen+g_site.opt_screen_rows+8),view=screen+0x3628;
    unsigned count=LD32(screen+g_site.opt_screen_rows);
    if(!ptr(rows)||!count||count>64)return;
    if(options_screen_active!=screen||options_rows_active!=rows) {
        options_screen_active=screen;options_rows_active=rows;options_scroll_valid=false;
    }
    bool page_changed=options_page_pending;options_page_pending=false;
    if(page_changed) {
        *(float*)(view+0x2c)=*(float*)(view+0x30)=0;
        options_scroll=0;options_scroll_valid=false;
        Cpu*c=kernel_current_cpu();if(c){Cpu saved=*c;c->x[0]=view;float ratio=1;memcpy(&c->v[0],&ratio,4);guest_call(c,0x7000d671d4);cpu_put_back(c,&saved);}
    }
    int scroll=atomic_exchange(&wheel,0);
    if(scroll)rt_opt_wheel_scrolled();
    if(!options_mouse_owns_focus(scroll!=0))return;
    float current=*(float*)(view+0x2c),height=*(float*)(view+0x48)-*(float*)(view+0x40);
    float content=*(float*)(view+0x28),maximum=fmaxf(0,content-height);
    if(isfinite(current)&&isfinite(maximum)&&maximum<10000) {
        if(scroll) {options_scroll=fmaxf(0,fminf(maximum,current-scroll*50.f));options_scroll_valid=true;}
        // Hover changes the highlighted row, never the view offset. Explicit
        // keyboard/controller navigation can take ownership of scrolling again.
        if(options_scroll_valid) {
            *(float*)(view+0x2c)=*(float*)(view+0x30)=options_scroll;
            if(scroll) {
                Cpu *c=kernel_current_cpu();if(c){Cpu saved=*c;c->x[0]=view;float ratio=1;memcpy(&c->v[0],&ratio,4);guest_call(c,0x7000d671d4);cpu_put_back(c,&saved);}
            }
        }
    }
    float box[4];unsigned kind;
    uint64_t row=options_row_at(screen,box,&kind);
    if(row) {
        if(!options_scroll_valid&&isfinite(current)){options_scroll=current;options_scroll_valid=true;}
        rt_opt_two_pointer(row,kind);
        Cpu *focus_cpu=kernel_current_cpu();if(focus_cpu)options_focus(focus_cpu,screen,row,kind);
        if(click_pending) {click_pending=false;Cpu*c=kernel_current_cpu();if(c)options_click(c,screen,row,kind,box);}
    }
}

static void options_click(Cpu *c,uint64_t screen,uint64_t row,unsigned kind,const float box[4]) {
    if(rt_opt_two_column(row)>=0) {
        uint64_t button=LD64(row+(kind==1?0x20:0x28));
        // Same native Decide request used by Options update: +0x38. The button
        // owns the animation/sound and later invokes its confirmed callback.
        // Calling row-decide directly here would bypass that native feedback.
        if(ptr(button)&&ptr(LD64(button)))call(c,LD64(LD64(button)+0x38),button,0,0);
        return;
    }
    unsigned action=0;
    if(kind==0) {
        bool want=point[0]<box[0] ? LD8(row+0x54)==0 : point[0]<(box[0]+box[2])*.5f;
        if(want==(LD8(row+0x54)!=0))return;
    } else if(kind==1&&rt_opt_two_column(row)<0) {
        float edge=fminf(36,(box[2]-box[0])*.2f);
        if(point[0]<box[0]+edge)action=1;
        else if(point[0]>box[2]-edge)action=2;
    }
    // The options rows are nested buttons, not the screen's cursor-node list.
    // Run the same row action and refresh as keyboard confirmation, once.
    uint64_t saved_action=LD32(screen+0x36c0);
    ST64(screen+0x36c8,row);ST32(screen+0x36c0,action);
    call(c,0x7000e30700,row,0,0);
    ST32(screen+0x36c0,saved_action);
    call(c,0x7000e2eed8,row,0,0);
    if(getenv("SAVAGEWIND_PC_CURSOR_LOG"))LOG("[pc-options-click] row %llx kind %u action %u\n",row,kind,action);
}
static void options_focus(Cpu *c,uint64_t screen,uint64_t row,unsigned kind) {
    // Screen's cursor type (+fc) is translated by its UI controller; it is
    // not the BoxCursorMgr array index. Resolve the actual active control.
    uint64_t ui=LD64(screen+0x28);if(!ptr(ui))return;
    uint64_t manager=LD64(ui+0xb18);if(!ptr(manager))return;
    unsigned target=(unsigned)call(c,0x7000f6e2c8,screen,0,0);if(target>1)return;
    uint64_t control=LD64(manager+0x18+8*target);if(!ptr(control))return;
    uint64_t button=LD64(row+(kind==0?0x18:kind==1?0x20:0x28));
    int32_t offset=(int32_t)LD32(screen+0x9c);
    uint64_t head=screen+0x88,link=LD64(head+8);
    for(unsigned i=0;i<256&&link!=head&&ptr(link);i++) {
        uint64_t node=link-offset;if(!ptr(node))break;
        if(LD64(node+0x18)==button&&LD64(node+0x20)==screen) {
            if(LD64(control+0x48)!=node||LD64(screen+0xe0)!=node||LD64(screen+0x36c8)!=row) {
                uint64_t view=screen+0x3628;float current=*(float*)(view+0x2c);
                // Activation changes the shared highlight and calls the native
                // Options help callback. No independent PC rectangle is drawn.
                call(c,0x7000f57da8,control,node,0);
                if(LD64(screen+0x36c8)!=row||rt_opt_two_column(row)>=0)call(c,0x7000e3047c,screen,button,0);
                ST8(screen+0x106,1);
                if(isfinite(current)) {
                    options_scroll=current;options_scroll_valid=true;
                    *(float*)(view+0x2c)=*(float*)(view+0x30)=current;
                }
            }
            break;
        }
        link=LD64(link+8);
    }
}
// Also used by the dual-row experiment for pad/keyboard column changes.
void pc_cursor_options_focus(uint64_t screen,uint64_t row,unsigned kind) {
    Cpu *c=kernel_current_cpu();if(c)options_focus(c,screen,row,kind);
}
static bool options_pointer(Cpu *c,uint64_t screens,uint64_t bounds) {
    (void)c;(void)bounds;
    uint64_t screen=LD64(screens+8*0x34);
    // Options tick handles both hover focus and direct row actions.
    return ptr(screen)&&LD8(screen+0xfe)==2&&point[1]>=-260&&point[1]<=230;
}

uint64_t pc_cursor_buttons(uint64_t b) {
    // Pointer confirmation consumes left click (normally Y). Reuse the bound
    // D-pad Left action for the sensor; controllers retain their native Y.
    if(pc_cursor_sensor_active()&&(b&(1ull<<12)))b=(b&~(1ull<<12))|8;

    uint64_t now=plat_now_ns();
    if(now<confirm_until)b|=1;
    if(item_message_active&&pc_cursor_active()&&now<item_confirm_until)b|=1;
    if(now<guide_until)b|=1ull<<guide_bit;
    if(dlc_screen&&now<dlc_back_until)b|=2;

    return b;
}
// The Sheikah Slate's Album and Hyrule Compendium turn their pages with the right stick. A wheel notch is one flick of
// it, so the game does the page, its limits and its sound (#1864): down is the next page, up the previous one. An opened
// picture turns the same way. Each of the slate's pages has its own screen slot; only the shown one's is filled.
int pc_cursor_page_stick(void) {
    static uint64_t until,next;static int way;
    if(!pc_cursor_active()||!g_site.screen_mgr||!g_site.pause_state||LD32(g_site.pause_state)!=2)return 0;
    uint64_t mgr=LD64(g_site.screen_mgr),arr=ptr(mgr)?LD64(mgr+0x30):0;
    if(!ptr(arr)||LD32(mgr+0x28)<=0x3e)return 0;
    static const uint64_t vtables[]={0x7001cea188ull,0x7001ce67b0ull,0x7001ce9080ull};  // 0x1f runes, 0x20 album, 0x21 compendium
    int page=-1;
    for(int i=0;i<3;i++){uint64_t s=LD64(arr+8*(0x1f+i));if(ptr(s)&&LD8(s+0xfe)==2&&LD64(s)==vtables[i])page=i;}
    if(page<0)return 0;
    bool modal=false;  // (a question over the page, such as deleting a picture)
    for(unsigned id=0x39;id<=0x3e;id+=5){uint64_t m=LD64(arr+8*id);if(ptr(m)&&LD8(m+0xfe)==2)modal=true;}
    if(page==0||modal){atomic_exchange(&wheel,0);return 0;}  // (nothing to turn: the notches don't wait for the map's zoom)
    uint64_t now=plat_now_ns();
    if(now<until)return way;
    if(now<next)return 0;
    int notches=atomic_exchange(&wheel,0);
    if(!notches)return 0;
    way=notches<0?1:-1;until=now+80000000;next=now+250000000;
    int left=abs(notches)-1;if(left>3)left=3;  // (a page per notch; a long spin stops soon after the hand does)
    if(left)atomic_fetch_add(&wheel,-way*left);
    if(getenv("SAVAGEWIND_PC_CURSOR_LOG"))LOG("[pc-slate-page] wheel %d, stick %d\n",notches,way);
    return way;
}
// The native text writer also serves non-dialogue UI; only speed up the
// MessageDialog's own text objects, even while the camera is active. Do not cache guest pointers across frames.
int rt_dialogue_fast(uint64_t text) {
    if(g_settings.text_speed!=TEXT_SPEED_FAST||!text||!g_site.screen_mgr)return 0;
    uint64_t mgr=LD64(g_site.screen_mgr);
    if(!ptr(mgr))return 0;
    uint64_t arr=LD64(mgr+0x30);unsigned count=LD32(mgr+0x28);
    if(!ptr(arr))return 0;
    for(unsigned i=0;i<count&&i<256;i++) {
        uint64_t screen=LD64(arr+8*i);
        if(ptr(screen)&&LD8(screen+0xfe)==2&&LD64(screen)==0x7001d4ed48ull&&
           (LD64(screen+0x318)==text||LD64(screen+0x320)==text))return 1;
    }
    return 0;
}
int rt_dialogue_instant(void) { return g_settings.text_speed == TEXT_SPEED_INSTANT; }
bool pc_cursor_hover_box(float box[4]) {
    if(!pc_cursor_active()||plat_now_ns()>hover_until)return false;
    uint64_t p[2]={hover_rect[0],hover_rect[1]};memcpy(box,p,16);return true;
}
bool pc_cursor_hover_pressed(void) { return pc_cursor_active()&&held; }
bool pc_cursor_rotate_drag(void) { return pc_cursor_active()&&rotate_mode&&held; }
static void set_hover_rect(const float box[4]) {
    uint64_t p[2];memcpy(p,box,16);
    hover_rect[0]=p[0];hover_rect[1]=p[1];hover_until=plat_now_ns()+50000000;
}
static void set_hover(float x,float y,float half) {
    float b[4]={x-half,y-half,x+half,y+half};set_hover_rect(b);
}
static void inventory_shift(Cpu *c,uint64_t s,float dx) {
    Cpu saved=*c;c->x[0]=s;memcpy(&c->v[0],&dx,4);guest_call(c,0x7000e3e398);cpu_put_back(c,&saved);
}

// Change only the native preview yaw target. Do not rotate translation or
// enter Rotate mode: that mode also hides the inventory information panes.
static void inventory_rotate(Cpu *c,float dx) {
    (void)c;
    uint64_t owner=LD64(0x7001e15fb8ull),actor=ptr(owner)?LD64(owner+0x48):0;
    if(!ptr(actor)||!isfinite(dx)||dx==0)return;
    float *yaw=(float*)(uintptr_t)0x7001e15fa8ull;
    if(!isfinite(yaw[0])||!isfinite(yaw[1]))return;
    if(g_settings.mirrored_world)dx=-dx;  // (his model is drawn flipped: exec.c pause_link_mirror)
    if(!preview_defaults_saved) {
        memcpy(preview_defaults,yaw,sizeof preview_defaults);preview_defaults_saved=true;
    }
    for(unsigned i=0;i<2;i++)yaw[i]=remainderf(yaw[i]+dx*.46f,360.f);
}

// AppMapDungeon has no ordinary menu cursor: the pink controls are projected
// by its own 3D camera. Use the current projected positions, not screen pixels
// or the capture panes (which remain in their original layout positions).
static bool beast_pointer(Cpu *c) {
    if(!g_site.beast_world || !g_site.screen_mgr || !g_site.pause_state)return false;
    uint64_t mgr=LD64(g_site.screen_mgr),screens=ptr(mgr)?LD64(mgr+0x30):0;
    uint64_t s=ptr(screens)&&LD32(mgr+0x28)>0x22?LD64(screens+8*0x22):0;
    if(!ptr(s)||LD64(s)!=0x7001ce7c18ull||LD8(s+0xfe)!=2||LD32(g_site.pause_state)!=2) {
        beast_rotating=false;beast_hover=-1;return false;
    }
    uint64_t wrapper=LD64(s+0x30),root=ptr(wrapper)?LD64(wrapper+0x18):0;
    if(!ptr(root)||!LD8(root+0x5a))return false;
    extern uint64_t renderer_present_count(void);
    uint64_t frame=renderer_present_count();
    if(beast_frame==frame)return true;
    beast_frame=frame;
    if(pointer_keyboard_input||pointer_gamepad_input||!position_inside) {
        beast_rotating=false;beast_hover=-1;return true;
    }
    unsigned budget=2048;
    uint64_t panel=pane_named(root,"Pa_SensorBox_00",0,&budget);
    uint64_t content=pane_named(panel,"N_All_00",0,&budget);
    if(ptr(content)&&(LD8(content+0x58)&1)&&LD8(content+0x5a)) {
        beast_rotating=false;beast_hover=-1;
        return true;
    }
    unsigned count=LD32(s+0x118c8);uint64_t array=LD64(s+0x118d0);
    if(count>11||!ptr(array))return true;
    int hit=-1;float distance=32.f*32.f;
    for(unsigned i=0;i<count;i++) {
        uint64_t p=LD64(array+8*i);if(!ptr(p))continue;
        float x=*(float*)(p+8),y=*(float*)(p+12);
        float d=(point[0]-x)*(point[0]-x)+(point[1]-y)*(point[1]-y);
        if(isfinite(d)&&d<distance){distance=d;hit=(int)i;}
    }
    uint64_t world=LD64(g_site.beast_world);
    unsigned kind=ptr(world)?LD32(world+0x64c38):UINT32_MAX;
    if(kind==3&&hit>=3)hit=-1;
    if(!beast_rotating&&hit>=0) {
        if(hit!=beast_hover) {
            // The native focus transition already owns its feedback. Do not
            // replay an extra cursor cue or restart the same focus animation.
            if((int32_t)LD32(s+0x118c4)!=hit)
                call(c,kind==3?g_site.beast_focus_axes:g_site.beast_focus_linear,s,hit,0);
            beast_hover=hit;
        }
        if(click_pending) {
            click_pending=false;
            if(kind==3)call(c,g_site.beast_confirm_axes,s,s+0x11820+hit*0x30,0);
            else call(c,g_site.beast_confirm_linear,s,0,0);
        }
        return true;
    }
    if(!beast_rotating)beast_hover=-1;
    if(frame_press&&hit<0&&fabsf(point[0])<590&&point[1]<275&&point[1]>-280) {
        // Release the native pink-control hover/preview before giving the
        // gesture to the camera. Otherwise its selection animation survives
        // under the drag even after the mouse button is released.
        if(kind!=3&&(int32_t)LD32(s+0x118c4)>=0)
            call(c,g_site.beast_focus_linear,s,UINT32_MAX,0);
        beast_rotating=true;hover_until=0;
    }
    if(beast_rotating) {
        click_pending=false;
        if(frame_held&&(gesture_delta[0]||gesture_delta[1])) {
            float *pitch=(float*)(s+0x3670),*yaw=(float*)(s+0x3674);
            float radius=*(float*)(s+0x3678);
            if(isfinite(*pitch)&&isfinite(*yaw)&&isfinite(radius)&&radius>0) {
                *pitch+=gesture_delta[1]*.006f;
                *yaw=remainderf(*yaw-gesture_delta[0]*.006f,6.28318530718f);
                call(c,g_site.beast_clamp_pitch,s,0,0);call(c,g_site.beast_wrap_yaw,s,0,0);
                *(float*)(s+0x36d0)=*(float*)(s+0x368c)+cosf(*pitch)*sinf(*yaw)*radius;
                *(float*)(s+0x36d4)=*(float*)(s+0x3690)-sinf(*pitch)*radius;
                *(float*)(s+0x36d8)=*(float*)(s+0x3694)+cosf(*pitch)*cosf(*yaw)*radius;
                uint64_t v=LD64(s+0x3698);
                if(ptr(v))call(c,LD64(v+0x20),s+0x3698,s+0x36a0,0);
            }
        }
        if(frame_release||!frame_held)beast_rotating=false;
    }
    return true;
}

static void inventory_pointer(Cpu *c) {
    if(LD32(g_site.pause_state)!=2)return;
    if(rotate_mode){atomic_exchange(&wheel,0);return;}  // Rotate owns the inventory: no page change waits for its end
    uint64_t mgr=LD64(g_site.screen_mgr),arr=ptr(mgr)?LD64(mgr+0x30):0;
    uint64_t s=ptr(arr)?LD64(arr+8*0x2e):0;
    if(!ptr(s)||LD64(s)!=0x7001cf9ad8ull||LD8(s+0xfe)!=2||LD32(s+0x3a48)!=0||LD64(s+0x38)!=c->x[0]||pointer_keyboard_input)return;
    uint64_t modal=LD64(arr+8*0x39);
    if(ptr(modal)&&LD8(modal+0xfe)==2)return;
    static uint64_t frame=UINT64_MAX;
    extern uint64_t renderer_present_count(void);
    uint64_t f=renderer_present_count();if(frame==f)return;frame=f;
    static int target=-1;
    bool refocus=false;
    // A gesture keeps its original owner until release, even when it crosses
    // the item grid. Do not let pending page motion or settling consume it.
    bool preview=gesture_down&&gesture_start[0]>=70&&gesture_start[1]<155&&gesture_start[1]>-260;
    if(preview) {
        target=-1;click_pending=false;hover_until=0;atomic_exchange(&wheel,0);
        if(gesture_dragged)inventory_rotate(c,gesture_delta[0]);
        return;
    }
    int total=LD32(s+0x363c),current=LD32(s+0x365c),scroll=atomic_exchange(&wheel,0);
    if(getenv("SAVAGEWIND_PC_CURSOR_LOG")&&(scroll||f%120==0))LOG("[pc-inventory-state] frame %llu page %d selected-page %u ring %u selected %u scroll %d target %d\n",f,current,LD32(s+0x3660),LD8(s+0x3a30),LD32(s+0x3650),scroll,target);
    if(total<1||total>100)return;
    for(unsigned i=0;i<7;i++) {
        char name[32];snprintf(name,sizeof name,"Pa_CategoryS_%02u",i);
        uint64_t pane=call(c,0x7000f6f800,s,(uintptr_t)name,0);
        if(!ptr(pane))continue;
        float x=*(float*)(pane+0x7c),y=*(float*)(pane+0x8c);
        if(fabsf(point[0]-x)<28&&fabsf(point[1]-y)<28) {
            set_hover(x,y,25);
            pointer_hover_sound(c,s,s+0x200+i);
            if(click_pending) {
                pointer_sound(c,s,"mc_Decide");
                int page=LD32(s+0x3708+0x80*i);
                if(page>=0&&page<total&&(unsigned)call(c,0x7000e71080,page,0,0)==i&&page!=current) {
                    // Rebuild the existing three-page ring around the page, as
                    // the screen does when it opens (not a global inventory
                    // refresh, which also restores unrelated pouch state). It
                    // also shows/hides each slot and places the neighbours: a
                    // bare refill left a slot hidden from an edge page, so A/D
                    // then slid onto an empty page (#360). A page slide still
                    // in flight is dropped, as the game's own jump does: the
                    // centre page goes back to rest (f_7000dc6fdc's stores),
                    // and the rebuild places the neighbours from it.
                    unsigned ring=LD8(s+0x3a30);
                    if(ring<3) {
                        ST32(s+0x365c,page);ST32(s+0x3660,page);
                        *(float*)(s+0x3668)=0;ST8(s+0x3678,0);ST8(s+0x3679,0);
                        uint64_t centre=LD64(s+0x3a18+8*ring),layout=ptr(centre)?LD64(centre+0x20):0;
                        uint64_t root=ptr(layout)?LD64(layout+0x18):0;
                        if(ptr(root)){*(float*)(root+0x30)=*(float*)(s+0x366c);ST32(root+0x38,0);ST8(root+0x58,LD8(root+0x58)|0x10);}
                        call(c,0x7000e3af74,s,0,0);
                        refocus=true;
                    }
                    target=-1;
                }
                click_pending=false;
                if(getenv("SAVAGEWIND_PC_CURSOR_LOG"))LOG("[pc-category] %u page %d current %d\n",i,target,current);
            }
        }
    }
    if(scroll){target=current-(scroll>0?1:-1);if(target<0)target=0;if(target>=total)target=total-1;}
    for(unsigned i=0;i<2;i++) {
        const char *name=i?"Pa_ArrowR_00":"Pa_ArrowL_00";
        uint64_t pane=call(c,0x7000f6f800,s,(uintptr_t)name,0);
        if(ptr(pane)&&fabsf(point[0]-*(float*)(pane+0x7c))<24&&fabsf(point[1]-*(float*)(pane+0x8c))<36&&click_pending) {
            target=current+(i?1:-1);if(target<0)target=0;if(target>=total)target=total-1;
            click_pending=false;
        }
    }
    bool dragging=gesture_down&&gesture_dragged&&gesture_start[0]<70&&gesture_start[1]<155;
    if(dragging) {
        target=-1;click_pending=false;
        inventory_shift(c,s,gesture_delta[0]);
        if(getenv("SAVAGEWIND_PC_CURSOR_LOG")&&gesture_delta[0])LOG("[pc-inventory-drag] %.1f page %u\n",gesture_delta[0],LD32(s+0x365c));
    } else if(target>=0&&target!=current) {
        inventory_shift(c,s,target>current?-500:500);
        if(getenv("SAVAGEWIND_PC_CURSOR_LOG"))LOG("[pc-inventory-page] %d -> %u target %d\n",current,LD32(s+0x365c),target);
    } else target=-1;
    int now=LD32(s+0x365c);
    if(now!=current) {
        ST32(s+0x3660,now);
        call(c,0x7000e3b20c,s,now,0);
        call(c,0x7000e3b550,s,0,0);
        // Native drag paging swaps the three cached pages but does not enable
        // the new page's item buttons. The normal navigation state transition
        // does that separately; wheel/category/drag input must do it as well.
        unsigned ring=LD8(s+0x3a30);
        for(unsigned i=0;i<3;i++) {
            uint64_t page=LD64(s+0x3a18+8*i);
            if(ptr(page))call(c,0x7000dc7040,page,i==ring&&LD32(s+0x368c)==0,0);
        }
        call(c,0x7000e3e284,s,now,now==0?1:0);
    }
    if(refocus) {
        // The focused cell now holds the new page's item, but its focus didn't
        // change, so the info pane kept the old page's item until the pointer
        // moved. Replay the screen's focus callback f_7000e3bacc on that cell:
        // it reads only the button's cell id (+0x44), so the screen's own copy
        // of the id stands in for the button.
        int cell=(int)LD32(s+0x3650);
        if(cell>=9&&cell<=0x44)call(c,0x7000e3bacc,s,s+0x3650-0x44,0);
    }
    if(!dragging&&(target<0||target==now)) {
        unsigned ring=LD8(s+0x3a30);
        uint64_t page=ring<3?LD64(s+0x3a18+8*ring):0,layout=ptr(page)?LD64(page+0x20):0;
        uint64_t pane=ptr(layout)?LD64(layout+0x18):0;
        if(ptr(pane)) {
            float dx=*(float*)(s+0x366c)-*(float*)(pane+0x30);
            if(isfinite(dx)&&fabsf(dx)>.25f&&fabsf(dx)<1000)inventory_shift(c,s,dx*.5f);
        }
    }
}

static bool map_guides(Cpu *c,uint64_t screens);
static bool map_sensor_panel(Cpu *c,uint64_t screen);

static bool native_special(Cpu *c,uint64_t screens,uint64_t bounds) {
    extern uint64_t renderer_present_count(void);
    uint64_t f=renderer_present_count();
    unsigned pause=LD32(g_site.pause_state);
    uint64_t quick=LD64(screens+8*0x2d),screen=LD64(screens+8*0x2a);
    bool is_quick=pause==4&&ptr(quick)&&LD64(quick)==0x7001cf51d8ull;
    bool inventory=ptr(LD64(screens+8*0x2f));
    bool is_map=pause==2&&!inventory&&ptr(screen)&&LD8(screen+0xfe)==2&&LD64(screen)==0x7001ce8298ull;
    if(!is_map&&!is_quick){map_down=false;map_anchor_active=map_picker_seen=map_zoom_anchored=false;map_canvas_active=false;map_view_valid=map_sent_valid=map_native_snapped=false;map_nav_ns=0;return false;}
    if(pointer_gamepad_input) {
        // Leave the original cursor/pan/zoom helpers in charge. In particular,
        // never restore the PC viewport or write the mouse cursor over a stick.
        map_release_to_controller();return false;
    }
    if(special_frame==f)return true;
    special_frame=f;
    uint64_t nav_now=plat_now_ns();
    float nav_dt=map_nav_ns&&nav_now>map_nav_ns?(float)(nav_now-map_nav_ns)/1e9f:0;
    map_nav_ns=nav_now;map_canvas_active=false;
    if(is_quick) {
        click_pending=false;hover_until=0;
        uint64_t list=LD64(quick+0x37a8);
        if(!ptr(list))return true;
        int count=(int)LD32(quick+0x3880);
        if(count<1||count>20)return true;
        int selected=-1,total=(int)LD32(list+0x2ac);
        if(total<1||total>21)total=count+1;
        for(int i=0;i<total;i++)if(LD32(quick+0x3884+4*i)==LD32(quick+0x387c))selected=i;
        int scroll=atomic_exchange(&wheel,0);
        if(scroll)quick_rest(QUICK_REST_NS);
        else scroll=-quick_step();
        if(scroll&&selected>=0) {
            int next=selected-scroll;if(next<0)next=0;if(next>=total)next=total-1;
            if(next!=selected) {
                call(c,0x7000d6c54c,list,next,1);
                call(c,0x7000e2785c,quick,next,0);
                if(getenv("SAVAGEWIND_PC_CURSOR_LOG"))LOG("[pc-quick-scroll] slot %d -> %d pending %d\n",selected,next,(int)LD32(quick+0x387c));
            }
        }
        return true;
    }
    // Sensor choices belong to AppMap itself. Use the animated panel's real
    // visibility, including the return from the compendium; input flags are
    // transient requests, not persistent modal state.
    if(map_sensor_panel(c,screen)) {
        map_down=false;map_anchor_active=map_picker_seen=false;map_view_valid=false;
        map_canvas_active=false;return false;
    }
    // A modal over the map owns normal hover/confirmation.
    uint64_t modal=LD64(screens+8*0x39);
    if(ptr(modal)&&LD8(modal+0xfe)==2){map_down=false;map_anchor_active=map_picker_seen=map_zoom_anchored=false;map_view_valid=false;return false;}
    // Editing an existing stamp opens a separate ScreenAppSystemWindow (0x3e).
    // Its Edit/Delete/Cancel nodes must use normal dialog navigation, not canvas input.
    modal=LD64(screens+8*0x3e);
    if(ptr(modal)&&LD8(modal+0xfe)==2){map_down=false;map_anchor_active=map_picker_seen=map_zoom_anchored=false;map_view_valid=false;return false;}
    // The prompt bar lies below the canvas: a click there presses the prompt's button (#451).
    if(!map_anchor_active&&!map_down&&map_guides(c,screens))return true;
    click_pending=false;
    uint64_t map=LD64(screen+0x3628),d=ptr(map)?LD64(map+0x8d8):0;
    if(!ptr(d))return true;
    // The stamp palette has nine square figure buttons (plus pin colors).
    // Map markers also use AnimButtons: one visible marker is not a palette.
    // Their bounds move into the viewport as the map zooms and pans.
    uint64_t group=LD64(screen+0x38),head=group+8,link=ptr(group)?LD64(head):0;
    unsigned palette_buttons=0;uint64_t hit_button=0;float hit_box[4];
    for(unsigned i=0;link!=head&&ptr(link)&&i<256;i++) {
        uint64_t b=link-8,pane=LD64(b+0x58);
        if((LD16(b+0x3a)&0x10)&&ptr(pane)) {
            float box[4];call(c,bounds,(uintptr_t)box,pane,0);
            float width=box[2]-box[0],height=box[3]-box[1];
            if(fabsf(width-64)<1&&fabsf(height-64)<1&&box[0]>=-640&&box[2]<=640&&box[1]>=-360&&box[3]<=360) {
                palette_buttons++;
                if(point[0]>=box[0]&&point[0]<=box[2]&&point[1]>=box[1]&&point[1]<=box[3]){hit_button=b;memcpy(hit_box,box,16);}
            }
        }
        link=LD64(link);
    }
    bool picker=palette_buttons>=9;
    if(picker&&!map_anchor_active) {
        map_anchor[0]=*(float*)(d+0x3868);map_anchor[1]=*(float*)(d+0x386c);map_anchor_active=true;
        if(getenv("SAVAGEWIND_PC_CURSOR_LOG"))LOG("[pc-map-anchor] picker lock %.2f %.2f\n",map_anchor[0],map_anchor[1]);
    }
    if(picker)map_picker_seen=true;
    if(map_anchor_active&&(picker||(!map_picker_seen&&plat_now_ns()<map_anchor_deadline))) {
        map_sent_valid=map_native_snapped=false;
        // Choosing a figure owns the pointer but retains the original viewport.
        // Otherwise the first hover after closing the palette can capture a
        // partially recentered view from the game's controller navigation.
        if(!map_view_valid) {
            map_view_center[0]=*(float*)(d+0x880);map_view_center[1]=*(float*)(d+0x884);map_view_valid=true;
        }
        *(float*)(d+0x880)=*(float*)(d+0x890)=map_view_center[0];
        *(float*)(d+0x884)=*(float*)(d+0x894)=map_view_center[1];
        *(float*)(d+0x870)=map_view_center[0]*(*(float*)(d+0x878));
        *(float*)(d+0x874)=map_view_center[1]*(*(float*)(d+0x878));
        // The chosen world location belongs to the picker until it confirms or cancels.
        // Mouse movement in the palette must never be sent to the map canvas underneath it.
        call(c,0x7000d8c780,d,(uintptr_t)map_anchor,0);
        call(c,0x7000d8c6bc,d,(uintptr_t)map_anchor,0);
        atomic_exchange(&wheel,0);map_down=false;
        if(hit_button) {
            set_hover((hit_box[0]+hit_box[2])*.5f,(hit_box[1]+hit_box[3])*.5f,fminf(32,(hit_box[2]-hit_box[0])*.5f));
            if(frame_release&&!gesture_dragged) {
                call(c,LD64(LD64(hit_button)+0x130),hit_button,0,0);
                call(c,LD64(LD64(hit_button)+0x38),hit_button,0,0);
                if(getenv("SAVAGEWIND_PC_CURSOR_LOG"))LOG("[pc-map-button] %llx point %.1f %.1f anchor %.2f %.2f\n",hit_button,point[0],point[1],map_anchor[0],map_anchor[1]);
            }
        }
        return true;
    }
    if(map_anchor_active) {
        map_anchor_active=map_picker_seen=map_zoom_anchored=false;
        if(getenv("SAVAGEWIND_PC_CURSOR_LOG"))LOG("[pc-map-anchor] unlock\n");
    }
    float zoom=*(float*)(d+0x878);
    if(!isfinite(zoom)||zoom<=0)return true;
    // Gameplay > Mirrored world: the canvas is drawn flipped about the layout's middle (exec.c flips the terrain, and
    // ui_layout.c moves the icons and the cursor to their mirrored places), while everything below works in the game's
    // own layout: the pointer is taken at its mirrored x here (the cursor sent, the icons snapped to, drags, the wheel's
    // anchor and the edge pan), and given back at the end. The prompt bar and the sensor's panel above aren't mirrored.
    bool mirrored=g_settings.mirrored_world;
    // Over the interactive map's icons or prompt the pointer isn't the map's (unless a drag brought it there): the game's
    // cursor stays where it was, nothing under them is snapped to and the edge doesn't pan.
    bool strip=!map_down&&map_strip_at(point[0],point[1])>=0;
    if(mirrored)point[0]=-point[0];
    // Wheel-zoom diagnostics (SAVAGEWIND_PC_CURSOR_LOG): the world point under the pointer as the game left the view last frame.
    float zoom_in_world[2]={(point[0]-*(float*)(d+0x870))/zoom,(point[1]-*(float*)(d+0x874))/zoom};
    // Recover an already escaped view as well as limiting future input. Clamp
    // the retained viewport too, otherwise idle-hover restoration brings it back.
    for(unsigned axis=0;axis<2;axis++) {
        float lo=*(float*)(d+0x8d0+4*axis),hi=*(float*)(d+0x8d8+4*axis);
        float center=pc_map_clamp_center(*(float*)(d+0x880+4*axis),lo,hi);
        *(float*)(d+0x880+4*axis)=*(float*)(d+0x890+4*axis)=center;
        *(float*)(d+0x870+4*axis)=center*zoom;
        if(map_view_valid)map_view_center[axis]=pc_map_clamp_center(map_view_center[axis],lo,hi);
    }
    float extra_y=output_map_extra_y();
    bool area=fabsf(point[0])<=633&&fabsf(point[1])<=285+extra_y;
    int scroll=atomic_exchange(&wheel,0);
    map_canvas_active=true;
    bool zooming=scroll||map_zoom_anchored||fabsf(zoom-*(float*)(d+0x888))>.001f;
    map_zooming=zooming;
    if(zooming)map_view_valid=false;
    else if(!map_view_valid) {
        map_view_center[0]=*(float*)(d+0x880);map_view_center[1]=*(float*)(d+0x884);map_view_valid=true;
    } else {
        // Native marker hover may request controller-style recentring. A PC hover
        // owns only the cursor: restore the viewport unless the player navigates.
        *(float*)(d+0x880)=*(float*)(d+0x890)=map_view_center[0];
        *(float*)(d+0x884)=*(float*)(d+0x894)=map_view_center[1];
        *(float*)(d+0x870)=map_view_center[0]*zoom;*(float*)(d+0x874)=map_view_center[1]*zoom;
    }
    if(area&&scroll) {
        if(!map_zoom_anchored) {
            // The world point under the pointer, as drawn now and before the game starts the zoom.
            float translation[2]={*(float*)(d+0x870),*(float*)(d+0x874)};
            pc_cursor_map_world(point,translation,zoom,map_zoom_world);
            memcpy(map_zoom_translation,translation,sizeof translation);memcpy(map_zoom_point,point,sizeof point);
            map_zoom_scale=zoom;map_zoom_anchored=true;map_zoom_have_step=map_zoom_rate_valid=false;map_zoom_rate_trend=0;
        }
        call(c,scroll>0?0x7000dc24a4:0x7000dc25e8,map,0,0);
        map_zoom_goal=*(float*)(d+0x888);  // the game's new zoom for this level
        if(getenv("SAVAGEWIND_PC_CURSOR_LOG"))LOG("[pc-map-wheel] %d zoom level %u goal %.3f\n",scroll,LD32(d+0x898),map_zoom_goal);
    }
    if(map_zoom_anchored) {
        // The game eases the zoom by itself and steps it once more after this hook, so the view it draws is one step past
        // the one anchored here and the point under the pointer slides. Drive the zoom from here instead: ease it toward
        // the game's goal, write the value one game step short of it so the game's own step lands exactly on it, and hold
        // the anchored world point under the pointer at that zoom, every frame. The game's step is read back from the
        // last frame and is never allowed to pass the goal.
        float goal=map_zoom_goal,now=map_zoom_scale;
        if(!isfinite(goal)||goal<=0||!isfinite(now)||now<=0)goal=now=zoom;
        // The game moves a fixed fraction of the way to its goal each step, so read that fraction back from the last frame.
        if(map_zoom_have_step&&isfinite(zoom-map_zoom_written)&&fabsf(goal-map_zoom_written)>1e-4f) {
            float seen=(zoom-map_zoom_written)/(goal-map_zoom_written);
            if(map_zoom_rate_valid)map_zoom_rate_trend=seen-map_zoom_rate;
            map_zoom_rate=seen;map_zoom_rate_valid=true;
            if(getenv("SAVAGEWIND_PC_CURSOR_LOG"))LOG("[pc-map-zoom-rate] frame %llu %.4f\n",f,map_zoom_rate);
        }
        float ease=1-expf(-fminf(.1f,nav_dt)*ZOOM_EASE_RATE),remaining=logf(goal/now);
        if(fabsf(remaining)<.002f)now=goal;else now*=expf(remaining*ease);
        float rate=map_zoom_have_step?fmaxf(0,fminf(.5f,map_zoom_rate+map_zoom_rate_trend)):(goal>now?.025f:.21f),room=goal-now;  // the fraction drifts a little each step: follow it
        float step=now==goal?0:rate*room/(1-rate);  // the game steps from now-step, so that it lands on now
        if(fabsf(step)>fabsf(room))step=room;
        if(hypotf(point[0]-map_zoom_point[0],point[1]-map_zoom_point[1])>.5f)
            pc_cursor_map_world(point,map_zoom_translation,map_zoom_scale,map_zoom_world);  // the pointer moved: anchor what is under it now
        float center[2];
        pc_map_anchor_center(point,map_zoom_world,now,center);
        for(unsigned axis=0;axis<2;axis++) {
            center[axis]=pc_map_clamp_center(center[axis],*(float*)(d+0x8d0+4*axis),*(float*)(d+0x8d8+4*axis));
            *(float*)(d+0x880+4*axis)=*(float*)(d+0x890+4*axis)=center[axis];
            map_zoom_translation[axis]=*(float*)(d+0x870+4*axis)=center[axis]*now;
        }
        map_zoom_written=*(float*)(d+0x878)=now-step;map_zoom_have_step=true;
        *(float*)(d+0x888)=goal;
        memcpy(map_zoom_point,point,sizeof point);map_zoom_scale=zoom=now;
        if(now==goal)map_zoom_anchored=false;
    }
    if(frame_press&&area) {
        map_down=true;map_dragged=false;
        memcpy(map_origin,point,sizeof point);memcpy(map_last,point,sizeof point);
    }
    if(map_down&&frame_held) {
        if(hypotf(point[0]-map_origin[0],point[1]-map_origin[1])>5)map_dragged=true;
        if(map_dragged) {
            map_zoom_anchored=false;
            float dx=(point[0]-map_last[0])/zoom,dy=(point[1]-map_last[1])/zoom;
            *(float*)(d+0x880)=pc_map_clamp_center(*(float*)(d+0x880)+dx,*(float*)(d+0x8d0),*(float*)(d+0x8d8));
            *(float*)(d+0x884)=pc_map_clamp_center(*(float*)(d+0x884)+dy,*(float*)(d+0x8d4),*(float*)(d+0x8dc));
            *(float*)(d+0x890)=*(float*)(d+0x880);*(float*)(d+0x894)=*(float*)(d+0x884);
        }
        memcpy(map_last,point,sizeof point);
    }
    float half_y=280+extra_y;
    float cursor[2]={fmaxf(-632,fminf(632,point[0])),fmaxf(-half_y,fminf(half_y,point[1]))},best_snap=1e9f;
    uint64_t snapped=0;
    // Native map markers need not be registered in the screen's AnimButton list.
    // A target changed from the point we sent last frame is the game's marker
    // candidate, not a delayed echo of the physical pointer.
    bool native_snap=false;
    if(map_sent_valid&&!frame_held&&!zooming&&area&&!strip) {
        float wx=*(float*)(d+0x3870),wy=*(float*)(d+0x3874);
        float changed=hypotf(wx-map_sent_world[0],wy-map_sent_world[1])*zoom;
        float x=wx*zoom+*(float*)(d+0x870),y=wy*zoom+*(float*)(d+0x874);
        float distance=hypotf(x-point[0],y-point[1]);
        if((changed>.1f||map_native_snapped)&&distance<(map_native_snapped?14:10)) {
            cursor[0]=x;cursor[1]=y;best_snap=distance;native_snap=true;
        }
    }
    link=ptr(group)?LD64(head):0;
    if(!frame_held&&!zooming&&area&&!strip)for(unsigned i=0;link!=head&&ptr(link)&&i<256;i++) {
        uint64_t button=link-8,pane=LD64(button+0x58);
        if((LD16(button+0x3a)&0x10)&&ptr(pane)) {
            float box[4];call(c,bounds,(uintptr_t)box,pane,0);
            float w=box[2]-box[0],h=box[3]-box[1];
            float x=(box[0]+box[2])*.5f,y=(box[1]+box[3])*.5f;
            float distance=hypotf(point[0]-x,point[1]-y),radius=button==map_snap_button?14:10;
            if(w>=10&&w<=80&&h>=10&&h<=80&&fabsf(x)<600&&fabsf(y)<285+extra_y&&distance<radius&&distance<best_snap) {
                best_snap=distance;snapped=button;cursor[0]=x;cursor[1]=y;
            }
        }
        link=LD64(link);
    }
    if(snapped!=map_snap_button&&snapped&&getenv("SAVAGEWIND_PC_CURSOR_LOG"))LOG("[pc-map-snap] frame %llu point %.1f %.1f cursor %.1f %.1f radius %.1f\n",f,point[0],point[1],cursor[0],cursor[1],best_snap);
    map_snap_button=snapped;
    if(native_snap&&!map_native_snapped&&getenv("SAVAGEWIND_PC_CURSOR_LOG"))LOG("[pc-map-snap-native] frame %llu point %.1f %.1f cursor %.1f %.1f distance %.1f\n",f,point[0],point[1],cursor[0],cursor[1],best_snap);
    map_native_snapped=native_snap;
    float keys[2],pan[2];extern void input_pc_map_axes(float out[2]);input_pc_map_axes(keys);
    if(mirrored)keys[0]=-keys[0];  // (A and D pan the way they go on screen, as the pointer at the edge does)
    float edge[2]={point[0],point[1]};
    // (with the interactive map on, the pointer goes on past the canvas to its prompt: the window's own edge pans then)
    if(!extra_y&&map_strip_up()&&point[1]<8-STRIP_LOW_Y)edge[1]=-280;
    pc_map_navigation(edge,keys[0],keys[1],!frame_held&&!strip&&!snapped&&!native_snap&&(pointer_test()||position_inside),nav_dt,zoom,extra_y,pan);
    if(!frame_held&&(pan[0]||pan[1])) {
        map_zoom_anchored=false;
        *(float*)(d+0x880)=pc_map_clamp_center(*(float*)(d+0x880)+pan[0],*(float*)(d+0x8d0),*(float*)(d+0x8d8));
        *(float*)(d+0x884)=pc_map_clamp_center(*(float*)(d+0x884)+pan[1],*(float*)(d+0x8d4),*(float*)(d+0x8dc));
        *(float*)(d+0x890)=*(float*)(d+0x880);*(float*)(d+0x894)=*(float*)(d+0x884);
        if(getenv("SAVAGEWIND_PC_CURSOR_LOG")&&f%30==0)LOG("[pc-map-pan] frame %llu keys %.0f %.0f delta %.2f %.2f center %.2f %.2f\n",f,keys[0],keys[1],pan[0],pan[1],*(float*)(d+0x880),*(float*)(d+0x884));
    }
    if(map_view_valid) {map_view_center[0]=*(float*)(d+0x880);map_view_center[1]=*(float*)(d+0x884);}
    if((!frame_held&&(pan[0]||pan[1]))||(map_down&&frame_held&&map_dragged)) {
        *(float*)(d+0x870)=*(float*)(d+0x880)*zoom;*(float*)(d+0x874)=*(float*)(d+0x884)*zoom;
    }
    if(area&&!strip) {
        float p[2],translation[2]={*(float*)(d+0x870),*(float*)(d+0x874)};
        pc_cursor_map_world(cursor,translation,zoom,p);
        memcpy(map_sent_world,p,sizeof p);map_sent_valid=true;
        call(c,0x7000d8c780,d,(uintptr_t)p,0);
        call(c,0x7000d8c6bc,d,(uintptr_t)p,0);
        if(zooming&&getenv("SAVAGEWIND_PC_CURSOR_LOG")) {
            uint64_t pane=call(c,0x7000f6f800,screen,(uintptr_t)"Pa_Cursor_00",0);
            LOG("[pc-map-zoom] frame %llu point %.1f %.1f zoom %.3f target %.3f center %.2f %.2f under-in %.2f %.2f under-out %.2f %.2f drawn %.1f %.1f\n",f,point[0],point[1],zoom,*(float*)(d+0x888),*(float*)(d+0x880),*(float*)(d+0x884),zoom_in_world[0],zoom_in_world[1],p[0],p[1],ptr(pane)?*(float*)(pane+0x7c):0.f,ptr(pane)?*(float*)(pane+0x8c):0.f);
        }
        if(getenv("SAVAGEWIND_PC_TRACK_LOG")&&f%10==0) {
            uint64_t pane=call(c,0x7000f6f800,screen,(uintptr_t)"Pa_Cursor_00",0);
            if(ptr(pane))LOG("[pc-map-track] frame %llu input %.2f %.2f drawn %.2f %.2f zoom %.3f\n",f,point[0],point[1],*(float*)(pane+0x7c),*(float*)(pane+0x8c),zoom);
        }
    }
    if(map_down&&frame_release) {
        if(!map_dragged&&area) {
            confirm_until=plat_now_ns()+80000000;
            map_select_until=plat_now_ns()+160000000;
            map_anchor[0]=*(float*)(d+0x3868);map_anchor[1]=*(float*)(d+0x386c);
            map_anchor_active=true;map_picker_seen=false;map_anchor_deadline=plat_now_ns()+400000000;
            if(getenv("SAVAGEWIND_PC_CURSOR_LOG"))LOG("[pc-map-anchor] click lock %.2f %.2f\n",map_anchor[0],map_anchor[1]);
        }
        if(getenv("SAVAGEWIND_PC_CURSOR_LOG"))LOG("[pc-map-release] drag %d select %d point %.1f %.1f\n",map_dragged,!map_dragged&&area,point[0],point[1]);
        map_down=false;
    }
    if(mirrored)point[0]=-point[0];  // (the pointer as it is on screen again, for the rest of the frame)
    return true;
}

static void special_diagnostics(Cpu *c,uint64_t screens) {
    if(!getenv("SAVAGEWIND_PC_DUMP_UI"))return;
    static uint64_t next;
    if(plat_now_ns()<next)return;
    next=plat_now_ns()+1000000000;
    uint64_t s=LD64(screens+8*0x2a);
    if(ptr(s)&&LD8(s+0xfe)==2&&LD64(s)==0x7001ce8298ull) {
        uint64_t map=LD64(s+0x3628),d=ptr(map)?LD64(map+0x8d8):0;
        if(ptr(d))LOG("[pc-map-data] map %llx data %llx trans %.2f %.2f zoom %.3f target %.3f center %.2f %.2f ctarget %.2f %.2f cursor %.2f %.2f target %.2f %.2f state %u\n",map,d,*(float*)(d+0x870),*(float*)(d+0x874),*(float*)(d+0x878),*(float*)(d+0x888),*(float*)(d+0x880),*(float*)(d+0x884),*(float*)(d+0x890),*(float*)(d+0x894),*(float*)(d+0x3868),*(float*)(d+0x386c),*(float*)(d+0x3870),*(float*)(d+0x3874),LD32(map+0xb350));
    }
    if(LD32(g_site.pause_state)!=4)return;
    s=LD64(screens+8*0x2d);
    if(!ptr(s)||LD64(s)!=0x7001cf51d8ull)return;
    uint64_t list=LD64(s+0x37a8);
    LOG("[pc-quick-data] count %u kind %u selected %d pending %d list %llx\n",LD32(s+0x3880),LD32(s+0x3738),(int)LD32(s+0x3878),(int)LD32(s+0x387c),list);
    const char *names[]={"N_ShortCutPos_00","N_ShortCutNow_00","N_ChangeLR_00"};
    for(unsigned i=0;i<3;i++) {
        uint64_t p=call(c,0x7000f6f800,s,(uintptr_t)names[i],0);
        if(ptr(p))LOG("[pc-quick-pane] %s %llx pos %.2f %.2f scale %.3f %.3f\n",names[i],p,*(float*)(p+0x7c),*(float*)(p+0x8c),*(float*)(p+0x70),*(float*)(p+0x84));
    }
    if(ptr(list))for(unsigned i=0;i<10;i++) {
        uint64_t item=call(c,0x7000d6fe80,list,i,0);
        if(ptr(item)) {
            uint64_t p=LD64(item+0x10);
            LOG("[pc-quick-item] %u entry %llx ptr %llx fields %llx %llx %llx pos %.2f %.2f\n",i,item,p,ptr(p)?LD64(p+0x10):0,ptr(p)?LD64(p+0x18):0,ptr(p)?LD64(p+0x20):0,*(float*)(item+0x50),*(float*)(item+0x54));
        }
    }
}

// The screen's cursor type is translated by the UI controller, not used as
// a manager-array index. Only that manager channel may focus this screen.
static bool hover_target(Cpu *c,uint64_t screen,unsigned target) {
    uint64_t ui=LD64(screen+0x28),router=ptr(ui)?LD64(ui+0x48):0;
    uint64_t vt=ptr(router)?LD64(router):0,resolve=ptr(vt)?LD64(vt+0x28):0;
    if(!ptr(resolve))return false;
    return call(c,resolve,router,LD8(screen+0xfc),0)==target;
}

static uint64_t quest_list(uint64_t screen) {
    if(!ptr(screen)||LD64(screen)!=0x7001cf9ad8ull||LD8(screen+0xfe)!=2)return 0;
    uint64_t lists=LD64(screen+0x390);
    if(LD32(screen+0x388)!=3||!ptr(lists))return 0;
    uint64_t list=LD64(lists+8);
    return ptr(list)&&LD64(list)==0x7001cdbb58ull?list:0;
}

// Adventure Log owns a virtualized list. Changing only BoxCursorControl leaves
// that list on the keyboard's old row; its next update restores the old focus.
// Select through the list's own node lookup and selection path instead. The
// native list then updates the highlight, quest details and sound together.
static bool native_item_list(uint64_t list) {
    if(!ptr(list))return false;
    uint64_t vt=LD64(list);
    // The five-row purchase list derives from the same native list class as
    // the selling grid, with its own vtable but the same selection contract.
    return vt==0x7001cdbb58ull||vt==0x7001cfcf78ull;
}
static bool quest_focus(Cpu *c,uint64_t screen,uint64_t node) {
    uint64_t vt=LD64(screen);
    if(vt!=0x7001cf9ad8ull&&vt!=0x7001ceb808ull&&screen!=shop_screen)return false;
    unsigned count=LD32(screen+0x388);uint64_t lists=LD64(screen+0x390);
    if(!ptr(lists)||count>8)return false;
    for(unsigned i=0;i<count;i++) {
        uint64_t list=LD64(lists+8*i);
        if(!native_item_list(list))continue;
        int index=(int)call(c,0x7000d6d710,list,node,0);
        if(index<0)continue;
        // 2dc is a scroll-page index, not the focused item. Selecting that
        // page rebuilds positions and makes a stationary pointer chase rows.
        // The cursor-only path updates 30c/310 and the native highlight.
        if((int)LD32(list+0x30c)!=index||(int)LD32(list+0x310)!=index)
            call(c,0x7000d6c870,list,(unsigned)index,0);
        return true;
    }
    return false;
}

static bool quest_scroll(Cpu *c,uint64_t screen) {
    if(!quest_list(screen)||LD32(screen+0x3a48)!=2||pointer_keyboard_input)return false;
    extern uint64_t renderer_present_count(void);
    uint64_t frame=renderer_present_count();
    if(quest_scroll_frame==frame)return true;
    uint64_t module=LD64(screen+0x3bb0),master=ptr(module)?LD64(module+0x300):0;
    if(!native_item_list(master))return false;
    unsigned category=LD32(master+0x2e8),count=LD32(screen+0x388);
    uint64_t lists=LD64(screen+0x390);
    if(!ptr(lists)||count>8)return false;
    // The registry also retains the category strip and hidden detail lists.
    // Only the visible row list in the selected category owns wheel scrolling.
    for(unsigned i=0;i<count;i++) {
        uint64_t list=LD64(lists+8*i);
        if(list==master||!native_item_list(list)||!(LD8(list+0x2c)&1)||
           LD32(list+0x2e8)!=category||LD32(list+0xc0)!=1)continue;
        unsigned columns=LD32(list+0x288);uint64_t array=LD64(list+0x290);
        uint64_t column=category<columns&&columns<=16&&ptr(array)?LD64(array+8*category):0;
        if(!ptr(column)||!LD32(column+0x29c))continue;
        // Child lists retain cached offscreen origins after category changes
        // (e.g. Side Quests at -1960,-380). Their viewport is positioned by
        // the outer category list; use that stable origin for wheel hit tests.
        float x=*(float*)(master+0x304),y=*(float*)(master+0x308);
        float left=x+*(float*)(column+0x2f8),right=x+*(float*)(column+0x300);
        float bottom=y+*(float*)(column+0x2fc),top=y+*(float*)(column+0x304);
        if(!isfinite(left)||!isfinite(right)||!isfinite(bottom)||!isfinite(top)||
           point[0]<left||point[0]>right||point[1]<bottom||point[1]>top)continue;
        int scroll=atomic_exchange(&wheel,0);if(!scroll)return false;
        float current=*(float*)(list+0x2d4),minimum=*(float*)(list+0x2b4),maximum=*(float*)(list+0x2bc);
        uint64_t view=LD64(column+0x10);unsigned rows=LD32(column+0x29c);
        if(!ptr(view)||rows>10000)return false;
        float row_height=*(float*)(view+0x34),stride=*(float*)(view+0x44),height=top-bottom;
        if(!isfinite(current)||!isfinite(minimum)||!isfinite(maximum)||maximum<minimum||
           !isfinite(row_height)||!isfinite(stride)||row_height<=0||stride<=0||height<=0)return false;
        // Categories share a virtual canvas, including space reserved for
        // empty preceding categories. Ask the game for this category's first
        // page origin; zero and the global extent are not its scroll bounds.
        float origin[2]={NAN,NAN};Cpu saved_origin=*c;
        c->x[0]=list;c->x[1]=0;c->x[2]=category;c->x[3]=(uintptr_t)origin;
        guest_call(c,0x7000d6ea78);cpu_put_back(c,&saved_origin);
        if(!isfinite(origin[1]))return false;
        minimum=fmaxf(minimum,-origin[1]);
        float content=row_height+(rows-1)*stride;
        maximum=fmaxf(minimum,fminf(maximum,minimum+fmaxf(0,content-height)));
        float next=fminf(maximum,fmaxf(minimum,current-scroll*stride)),delta=next-current;
        quest_scroll_frame=frame;hover_leave();hover_until=0;
        if(delta) {
            // Queue the native scroll for its own tick, as stick scrolling does.
            // Immediate mode rebuilds row layouts while the cursor manager is
            // still traversing them, which can displace or hide the list.
            Cpu saved=*c;c->x[0]=list;c->x[1]=0;memcpy(&c->v[0],&delta,4);
            guest_call(c,0x7000d6e8e0);cpu_put_back(c,&saved);
        }
        return true;
    }
    return false;
}

// These category panes belong to nested button layouts, not the screen root.
static uint64_t button_parent_named(uint64_t screen,const char *name) {
    uint64_t head=screen+0x88,link=LD64(head+8);int offset=(int)LD32(screen+0x9c);
    for(unsigned i=0;ptr(link)&&link!=head&&i<256;i++,link=LD64(link+8)) {
        uint64_t node=link-offset,button=LD64(node+0x18);
        uint64_t layout=ptr(button)?LD64(button+0x20):0,parent=ptr(layout)?LD64(layout+0x18):0;
        if(ptr(parent)&&strncmp((char*)(uintptr_t)(parent+0xb8),name,40)==0)return LD64(button+0x60);
    }
    return 0;
}

static bool quest_categories(Cpu *c,uint64_t screen) {
    if(!quest_list(screen)||LD32(screen+0x3a48)!=2)return false;
    uint64_t quest=LD64(screen+0x3bb0),list=ptr(quest)?LD64(quest+0x300):0;
    // The outer list switches categories and creates their nested row lists.
    // It has no row cursor nodes; those belong to the registered child lists.
    if(!native_item_list(list))return false;
    for(unsigned category=0;category<4;category++) {
        char name[40];snprintf(name,sizeof name,"Pa_ChallengeCategory_%02u",category);
        uint64_t pane=button_parent_named(screen,name);float box[4];
        bool valid=ptr(pane)&&options_box(pane,box);
        if(!valid)continue;
        // A category layout is 211 px wide although icons are 58 px apart.
        // Its 32 px cursor pane identifies the actual icon without overlap.
        float x=*(float*)(pane+0x7c),y=*(float*)(pane+0x8c);
        box[0]=x-(category==0?31:25);box[1]=y-25;box[2]=x+(category==0?31:25);box[3]=y+25;
        if(point[0]<box[0]||point[0]>box[2]||point[1]<box[1]||point[1]>box[3])continue;
        set_hover_rect(box);
        pointer_hover_sound(c,screen,screen+0x300+category);
        if(click_pending) {
            click_pending=false;
            pointer_sound(c,screen,"mc_Decide");
            unsigned count=LD32(list+0x288);uint64_t columns=LD64(list+0x290);
            uint64_t column=category<count&&ptr(columns)?LD64(columns+8*category):0;
            // Locked/empty categories retain the game's disabled behavior.
            if(ptr(column)&&LD32(column+0x29c)>0&&!LD8(column+0x38c)&&!LD8(column+0x38d)&&LD32(list+0x2e8)!=category) {
                // Schedule the normal transition; immediate mode rebuilds
                // nested controls while BoxCursorMgr is still using them.
                call(c,0x7000d6c244,list,0,category);
            }
        }
        return true;
    }
    return false;
}

static uint64_t pane_named(uint64_t pane,const char *name,unsigned depth,unsigned *budget) {
    if(!ptr(pane)||depth>32||!*budget)return 0;
    --*budget;
    if(strncmp((char*)(uintptr_t)(pane+0xb8),name,40)==0)return pane;
    uint64_t head=pane+0x20,link=LD64(head+8);
    while(ptr(link)&&link!=head&&*budget) {
        uint64_t found=pane_named(link-8,name,depth+1,budget);
        if(found)return found;
        link=LD64(link+8);
    }
    return 0;
}

static bool map_sensor_panel(Cpu *c,uint64_t screen) {
    uint64_t panel=call(c,0x7000f6f800,screen,(uintptr_t)"Pa_SensorBox_00",0);
    unsigned budget=512;uint64_t all=pane_named(panel,"N_All_00",0,&budget);
    return ptr(all)&&(LD8(all+0x58)&1)&&LD8(all+0x5a)>0;
}

// DLCWindow scrolls a native page list, rather than BoxCursor rows. The title
// remains loaded underneath it and must not react to the same mouse gesture.
static void dlc_pointer(Cpu *c) {
    uint64_t s=dlc_screen;
    extern uint64_t renderer_present_count(void);
    uint64_t frame=renderer_present_count();
    if(!ptr(s)||dlc_frame==frame)return;
    dlc_frame=frame;
    if(pointer_keyboard_input||!position_inside||LD32(s+0x38c0)!=1||
       !(LD16(s+0x2aa)&0x40))return;
    uint64_t list=LD64(s+0x3628);
    if(!ptr(list)||LD64(list)!=0x7001cdbb58ull)return;
    int count=LD32(list+0x2ac),current=LD32(list+0x2dc);
    if(count<1||count>32||current<0||current>=count)return;
    int step=-atomic_exchange(&wheel,0);
    if(frame_press)dlc_drag=0;
    if(gesture_down&&gesture_dragged) {
        dlc_drag+=gesture_delta[1];click_pending=false;
        int pages=(int)(dlc_drag/80);
        if(pages){step+=pages;dlc_drag-=pages*80;}
    }
    uint64_t layout=LD64(s+0x30),root=ptr(layout)?LD64(layout+0x18):0;
    const char *names[]={"Pa_ArrowU_00","Pa_ArrowD_00","Pa_GuideY_00","Pa_GuideB_00"};
    for(unsigned i=0;i<4;i++) {
        if((i==0&&current==0)||(i==1&&current==count-1))continue;
        unsigned budget=2048;uint64_t pane=pane_named(root,names[i],0,&budget);float box[4];
        if(!options_box(pane,box))continue;
        if(i>=2)box[0]=fmaxf(box[0],440);
        box[2]=fminf(box[2],632);
        if(point[0]<box[0]||point[0]>box[2]||point[1]<box[1]||point[1]>box[3])continue;
        set_hover_rect(box);pointer_hover_sound(c,s,pane);
        if(click_pending) {
            click_pending=false;
            if(i<2)step+=i?1:-1;
            else if(i==2) {
                // Queue the request consumed by the native Staff Credits tick.
                ST8(s+0x38c4,1);pointer_sound(c,s,"mc_Decide");
            } else dlc_back_until=plat_now_ns()+50000000;
        }
        break;
    }
    int next=current+step;if(next<0)next=0;if(next>=count)next=count-1;
    if(next!=current)call(c,0x7000d6c54c,list,next,0);
}

static bool pause_headers(Cpu *c,uint64_t screen,uint64_t screens,unsigned count) {
    if(!quest_list(screen)||count<=0x2f)return false;
    // Submenus retain the pause screen underneath them, but own the input.
    for(unsigned i=0x30;i<=0x3a&&i<count;i++) {
        uint64_t modal=LD64(screens+8*i);
        if(ptr(modal)&&LD8(modal+0xfe)==2)return false;
    }
    uint64_t header=LD64(screens+8*0x2f);
    if(!ptr(header)||LD8(header+0xfe)!=2)return false;
    unsigned current=LD32(screen+0x3a48);
    if(current>2)return false;
    // A page change in progress: its leaving state (one per page) runs until the next page becomes the current one. The
    // two pages alone don't tell: after a teleport the menu opens on the inventory with the next page of its last visit
    // (#1330).
    uint64_t state=LD64(screen+0x190);
    if(LD32(screen+0x3a4c)!=current&&(state==0x7001e2f148ull||state==0x7001e2f3e8ull||state==0x7001e2f448ull))return false;
    for(unsigned side=0;side<2;side++) {
        float half=current==0?(side?40.f:70.f):46.f;
        float center=side?150.f:-150.f;
        float dy=output_pause_extra_y();
        float box[4]={center-half,272+dy,center+half,327+dy};
        // Both animated text copies share one fixed hit area with the key
        // hint above them. Never let hover geometry follow their animation.
        if(point[0]<box[0]||point[0]>box[2]||point[1]<box[1]||point[1]>box[3])continue;
        int next=side?(current==0?1:current==2?0:-1):(current==0?2:current==1?0:-1);
        if(next<0)return false;
        set_hover_rect(box);
        pointer_hover_sound(c,screen,screen+0x100+side);
        if(click_pending) {
            click_pending=false;
            pointer_sound(c,screen,"mc_Decide");
            ST32(screen+0x3a4c,next);
            // The normal page-change state performs exit/enter and animation.
            call(c,0x7001403a88,screen+0x178,0x7001e2f4a8ull,0);
        }
        return true;
    }
    return false;
}

// The button prompts along the bottom of the pause menu (Sort, Select, Back, Rotate...) and the one beside Link's
// preview. Clicking one presses its button, so actions whose keyboard binding is a mouse button the pointer keeps for
// itself (Sort is left click by default) stay reachable (#346). Each prompt is a T_Icon_00 glyph (U+E040.. A B X Y,
// runtime/nvn/glyphs.c) beside its T_Guide_00 label; hidden slots fade their N_InOut_00 group out.
static int guide_button(uint16_t glyph) {
    switch(glyph) {
    case 0xE040: case 0xE041: case 0xE042: case 0xE043: return glyph-0xE040;  // A B X Y
    case 0xE044: return 6;  case 0xE045: return 7;   // L R
    case 0xE046: return 8;  case 0xE047: return 9;   // ZL ZR
    case 0xE04B: return 10; case 0xE04C: return 11;  // Plus Minus
    case 0xE056: return 4;  case 0xE057: return 5;   // stick presses
    default: return -1;
    }
}
static bool pane_shown(uint64_t pane) {
    return ptr(pane)&&(LD8(pane+0x58)&1)&&LD8(pane+0x5a)>=0x80;  // visible, global alpha at least half
}
static bool guide_hit(Cpu *c,uint64_t info,unsigned i,const char *slot,uint64_t icon,uint64_t label,uint64_t area,float dy);
static bool pause_guides(Cpu *c,uint64_t screen,uint64_t screens,unsigned count) {
    if(!ptr(screen)||LD64(screen)!=0x7001cf9ad8ull||LD8(screen+0xfe)!=2||count<=0x2f)return false;
    for(unsigned i=0x30;i<=0x3a&&i<count;i++) {
        uint64_t modal=LD64(screens+8*i);
        if(ptr(modal)&&LD8(modal+0xfe)==2)return false;
    }
    uint64_t info=LD64(screens+8*0x2f),name=ptr(info)?LD64(info+0xd0):0;
    if(!ptr(info)||LD8(info+0xfe)!=2||!ptr(name)||strncmp((char*)(uintptr_t)name,"PauseMenuInfo_00",17))return false;
    static const char *const slots[]={"Pa_RotateGuide_00","Pa_Guide_00","Pa_Guide_01","Pa_Guide_02","Pa_Guide_03","Pa_Guide_04"};
    for(unsigned i=0;i<sizeof slots/sizeof*slots;i++) {
        uint64_t slot=call(c,0x7000f6f800,info,(uintptr_t)slots[i],0);
        unsigned budget=8;uint64_t group=pane_named(slot,"N_InOut_00",0,&budget);
        budget=8;uint64_t icon=pane_named(group,"T_Icon_00",0,&budget);
        budget=8;uint64_t label=pane_named(group,"T_Guide_00",0,&budget);
        if(i==0){rotate_info=info;rotate_group=group;}
        if(!pane_shown(slot)||!pane_shown(group))continue;
        float box[4],dy=0;
        if(options_box(icon,box))dy=hud_pause_anchor((box[1]+box[3])*.5f,360)*output_pause_extra_y();
        if(guide_hit(c,info,i,slots[i],icon,label,0,dy))return true;
    }
    return false;
}
// The map's prompt bar (Sheikah Sensor, Hero's Path, Zoom...) belongs to the slate frame AppHome_00 (#451). Its
// prompts are drawn through a capture texture: the glyph sits in N_CaptureText_00 in local coordinates, and the
// P_Text_00 picture in N_InOut_00 shows it on screen.
static bool map_guides(Cpu *c,uint64_t screens) {
    uint64_t home=LD64(screens+8*0x2c),name=ptr(home)?LD64(home+0xd0):0;
    if(!ptr(home)||LD8(home+0xfe)!=2||!ptr(name)||strncmp((char*)(uintptr_t)name,"AppHome_00",11))return false;
    uint64_t root=call(c,0x7000f6f800,home,(uintptr_t)"RootPane",0);
    static const char *const slots[]={"Pa_Guide_00","Pa_Guide_01","Pa_Guide_02","Pa_Guide_03","Pa_Guide_04","Pa_Guide_05"};
    for(unsigned i=0;i<sizeof slots/sizeof*slots;i++) {
        unsigned budget=256;uint64_t slot=pane_named(root,slots[i],0,&budget);
        budget=8;uint64_t group=pane_named(slot,"N_InOut_00",0,&budget);
        budget=8;uint64_t picture=pane_named(group,"P_Text_00",0,&budget);
        budget=8;uint64_t capture=pane_named(slot,"N_CaptureText_00",0,&budget);
        budget=8;uint64_t icon=pane_named(capture,"T_Icon_00",0,&budget);
        if(!pane_shown(slot)||!pane_shown(group)||!pane_shown(picture))continue;
        if(guide_hit(c,home,i,slots[i],icon,0,picture,-output_map_extra_y()))return true;
    }
    return false;
}
// One prompt: its glyph names the button; the box is the glyph with its label, or the picture that shows both.
static bool guide_hit(Cpu *c,uint64_t info,unsigned i,const char *slot,uint64_t icon,uint64_t label,uint64_t area,float dy) {
    if(!pane_shown(icon))return false;
    uint64_t glyphs=LD64(icon+0xe0);
    int button=ptr(glyphs)?guide_button(LD16(glyphs)):-1;
    float box[4],text[4];
    if(button<0||!options_box(area?area:icon,box))return false;
    if(pane_shown(label)&&options_box(label,text)) {
        box[0]=fminf(box[0],text[0]);box[1]=fminf(box[1],text[1]);
        box[2]=fmaxf(box[2],text[2]);box[3]=fmaxf(box[3],text[3]);
    }
    box[1]+=dy-4;box[3]+=dy+4;
    if(point[0]<box[0]||point[0]>box[2]||point[1]<box[1]||point[1]>box[3])return false;
    set_hover_rect(box);
    pointer_hover_sound(c,info,info+0x400+i);
    if(click_pending) {
        // The game plays the action's own sound: no extra cue here.
        click_pending=false;
        guide_bit=(unsigned)button;guide_until=plat_now_ns()+80000000;
        if(getenv("SAVAGEWIND_PC_CURSOR_LOG"))LOG("[pc-guide] %s button %d\n",slot,button);
    }
    return true;
}

// Other menus enter a button once per hover, rather than replaying its focus
// callback whenever the screen rebuilds a transient cursor field.
static bool hover_enter(Cpu *c,uint64_t control,uint64_t screen,uint64_t node,uint64_t activate) {
    if(hover_control==control&&hover_screen==screen&&hover_node==node)return false;
    hover_control=control;hover_screen=screen;hover_node=node;
    if(LD64(control+0x48)==node)return false;
    call(c,activate,control,node,0);ST8(screen+0x106,1);
    return true;
}

static bool dialogue_choices(Cpu *c,uint64_t screens,unsigned count) {
    if(!dialogue_active)return false;
    uint64_t s=0;
    for(unsigned i=0;i<count&&i<256;i++) {
        uint64_t candidate=LD64(screens+8*i);
        if(ptr(candidate)&&LD64(candidate)==0x7001d4ed48ull&&LD8(candidate+0xfe)==2){s=candidate;break;}
    }
    if(!s)return false;
    uint64_t head=s+0x88,link=LD64(head+8);int offset=(int)LD32(s+0x9c);
    for(unsigned i=0;ptr(link)&&link!=head&&i<8;i++,link=LD64(link+8)) {
        uint64_t node=link-offset,vt=LD64(node),button=LD64(node+0x18);
        uint64_t pane=ptr(button)?LD64(button+0x60):0;float box[4];
        if(!ptr(vt)||!options_box(pane,box)||box[0]<840||box[0]>1265||box[1]<-320||box[3]>320)continue;
        // The two manager channels run separately. Text advance must never
        // confirm a response merely because its channel has not run yet.
        if((call(c,LD64(vt+0x28),node,0,0)|call(c,LD64(vt+0x28),node,1,0))&1)return true;
    }
    return false;
}

// Wheel navigation on the selling category strip skips empty/unavailable
// columns, using the same native transition as a direct category click.
static void shop_category_scroll(Cpu *c,uint64_t list,uint64_t array,unsigned columns,int scroll) {
    int current=(int)LD32(list+0x2e8),step=scroll>0?-1:1;
    if(!scroll||current<0||current>=(int)columns)return;
    for(int next=current+step;next>=0&&next<(int)columns;next+=step) {
        uint64_t column=LD64(array+8*next);
        if(!ptr(column)||!LD32(column+0x29c)||LD8(column+0x38c)||LD8(column+0x38d))continue;
        call(c,0x7000d6c244,list,0,next);
        return;
    }
}

// The list page index is global across all columns (including unavailable
// categories), while each column stores its own page count.
static void shop_page_scroll(Cpu *c,uint64_t list,uint64_t array,unsigned columns,int scroll) {
    unsigned col=LD32(list+0x2e8);
    if(!scroll||col>=columns)return;
    unsigned first=0;
    for(unsigned i=0;i<col;i++) {
        uint64_t column=LD64(array+8*i);
        unsigned pages=ptr(column)?LD32(column+0x2f4):0;
        if(pages>1000||first+pages>1000)return;
        first+=pages;
    }
    uint64_t column=LD64(array+8*col);
    unsigned pages=ptr(column)?LD32(column+0x2f4):0;
    int current=(int)LD32(list+0x2dc),next=current+(scroll>0?-1:1);
    if(!pages||pages>1000||current<(int)first||current>=(int)(first+pages))return;
    if(next>=(int)first&&next<(int)(first+pages))call(c,0x7000d6c54c,list,next,0);
    else shop_category_scroll(c,list,array,columns,scroll);
}

static bool shop_pointer(Cpu *c) {
    uint64_t s=shop_screen;
    if(!ptr(s)||pointer_keyboard_input)return false;
    uint64_t lists=LD64(s+0x390),list=ptr(lists)&&LD32(s+0x388)?LD64(lists):0;
    if(!native_item_list(list))return false;
    unsigned columns=LD32(list+0x288);uint64_t array=LD64(list+0x290);
    if(columns>16||!ptr(array))return false;
    for(unsigned i=0;i<7;i++) {
        char name[32];snprintf(name,sizeof name,"Pa_CategoryS_%02u",i);
        uint64_t pane=call(c,0x7000f6f800,s,(uintptr_t)name,0);float box[4];
        if(!options_box(pane,box))continue;
        float x=*(float*)(pane+0x7c),y=*(float*)(pane+0x8c);
        if(fabsf(point[0]-x)>28||fabsf(point[1]-y)>28)continue;
        set_hover(x,y,27);
        int scroll=atomic_exchange(&wheel,0);
        if(scroll) {
            shop_category_scroll(c,list,array,columns,scroll);
            return true;
        }
        if(click_pending) {
            click_pending=false;
            uint64_t column=i<columns?LD64(array+8*i):0;
            if(ptr(column)&&LD32(column+0x29c)&&!LD8(column+0x38c)&&!LD8(column+0x38d))
                call(c,0x7000d6c244,list,0,i);
        }
        return true;
    }
    int scroll=atomic_exchange(&wheel,0);
    if(scroll)shop_page_scroll(c,list,array,columns,scroll);
    return false;
}

static float dialogue_extra_y(void) {
#ifdef SW_METAL
    return 0;
#else
    float shape=output_view_shape();
    return g_settings.hud_edges&&shape>0&&shape<1?360*(1/shape-1):0;
#endif
}

static bool quantity_pointer(Cpu *c,uint64_t screens,unsigned count) {
    if(!dialogue_active)return false;
    for(unsigned i=0;i<count&&i<256;i++) {
        uint64_t screen=LD64(screens+8*i);
        if(!ptr(screen)||LD64(screen)!=0x7001d4ed48ull||LD8(screen+0xfe)!=2)continue;
        int max=(int)LD32(screen+0x750),value=(int)LD32(screen+0x754);
        if(max<1||max>999999||value<1||value>max||!ptr(LD64(screen+0x650)))continue;
        uint64_t pane=LD64(screen+0x650);float cx=*(float*)(pane+0x7c),cy=*(float*)(pane+0x8c);
        if(!isfinite(cx)||!isfinite(cy)||fabsf(cx)>640||fabsf(cy)>360)continue;
        if(quantity_screen!=screen||(plat_now_ns()>quantity_until&&!quantity_hold)){quantity_edit=false;quantity_request=-1;quantity_hold=0;}
        quantity_screen=screen;quantity_max=max;quantity_value=value;quantity_until=plat_now_ns()+100000000;
        // 640/648 are animation controllers, not panes. Resolve the real
        // arrow panes alongside T_Num_00 and hit-test their rendered locations.
        uint64_t root=LD64(pane+0x18);unsigned budget=80;
        uint64_t left=pane_named(root,"Pa_ArrowL_00",0,&budget);budget=80;
        uint64_t right=pane_named(root,"Pa_ArrowR_00",0,&budget);
        bool row=fabsf(point[1]-(cy-dialogue_extra_y()))<=22;
        bool dec=ptr(left)&&row&&fabsf(point[0]-*(float*)(left+0x7c))<=18;
        bool inc=ptr(right)&&row&&fabsf(point[0]-*(float*)(right+0x7c))<=18;
        bool number=row&&fabsf(point[0]-cx)<=28,over=dec||inc||number;
        // Feedback belongs to the original arrow panes. Keep their disabled
        // animation at the limits; hover scales only an available arrow.
        bool mouse=!pointer_keyboard_input;
        if(ptr(left)) {
            float scale=mouse&&dec&&value>1?(quantity_hold<0?1.12f:1.20f):1.f;
            *(float*)(left+0x48)=*(float*)(left+0x4c)=scale;
        }
        if(ptr(right)) {
            float scale=mouse&&inc&&value<max?(quantity_hold>0?1.12f:1.20f):1.f;
            *(float*)(right+0x48)=*(float*)(right+0x4c)=scale;
        }
        if(mouse) {
            if(dec&&value>1)pointer_hover_sound(c,screen,left);
            else if(inc&&value<max)pointer_hover_sound(c,screen,right);
            else if(number)pointer_hover_sound(c,screen,pane);
        }
        int request=atomic_exchange(&quantity_request,-1);
        uint64_t now=plat_now_ns();
        if(frame_press&&(dec||inc)&&!quantity_hold) {
            quantity_hold=inc?1:-1;quantity_repeat_at=now+350000000;
            request=value+quantity_hold;quantity_edit=false;click_pending=false;
        }
        if(quantity_hold) {
            if(!gesture_down||frame_release||pointer_keyboard_input) {
                quantity_hold=0;click_pending=false;
            } else if(now>=quantity_repeat_at) {
                request=value+quantity_hold;quantity_repeat_at=now+70000000;
            }
        }
        if(over&&click_pending) {
            click_pending=false;hover_until=0;
            if(dec){request=value-1;quantity_edit=false;}
            else if(inc){request=value+1;quantity_edit=false;}
            else {
                quantity_edit=true;quantity_replace=true;
                pointer_sound(c,screen,"mc_Decide");
            }
        } else if(click_pending)quantity_edit=false;
        if(request>=0) {
            if(request<1)request=1;if(request>max)request=max;
            ST32(screen+0x754,request);quantity_value=request;
            call(c,0x70013f59f8,screen,0,0);
            if(request!=value)pointer_sound(c,screen,"mc_CursorMove");
        }
        // Render editing feedback with the game's TextBox and font. No host
        // overlay: hover tints the number; editing adds a blinking text caret.
        if(LD64(pane)==0x7001d0e878ull) {
            uint32_t color=quantity_edit?0xff8ce8ffu:number?0xffffe0a0u:0xffffffffu;
            ST32(pane+0xf0,color);ST32(pane+0xf4,color);
            char digits[24];snprintf(digits,sizeof digits,"%d%s",(int)quantity_value,
                quantity_edit&&(now/500000000)%2==0?"|":"");
            uint16_t text[24];unsigned len=0;
            while(digits[len]&&len<23){text[len]=(unsigned char)digits[len];len++;}text[len]=0;
            call(c,LD64(LD64(pane)+0x140),pane,(uintptr_t)text,len);
        }
        return over||quantity_edit||quantity_hold;
    }
    return false;
}

// The game thread publishes only numbers and pane coordinates. Expire the
// snapshot when the inventory manager stops ticking (including on close).
typedef struct {
    DurabilityLabel labels[DURABILITY_LABELS];
    int count;
    uint64_t until;
    bool quick;  // (the numbers are over a quick selector, not the inventory)
} DurabilitySet;
static SDL_SpinLock durability_lock;
static DurabilitySet durability_now;  // the frame the game is making
// A picture waits in the queue while the game makes the next one, and the tiles move from one to the next: each picture
// keeps its own numbers, or they would run a frame ahead of the tiles.
static DurabilitySet durability_sent[8], durability_shown;
static unsigned durability_pictures;
// What the numbers are, read before the game moves its screens. Where they go is read when the screen is drawn
// (inventory_durability_drawn): by then its tiles are where the picture has them.
typedef struct {
    uint64_t screen, bounds, until;  // (screen 0: none)
    bool quick, bottom;
    int reach;  // (a quick selector: tiles shown to each side of the middle one)
    struct { uint64_t item; DurabilityLabel label; } tiles[DURABILITY_LABELS];  // (maximum 0: no number)
} DurabilityHeld;
static DurabilityHeld durability_held;
unsigned inventory_durability_sent(void) {
    SDL_LockSpinlock(&durability_lock);
    unsigned picture = durability_pictures++ % 8;
    durability_sent[picture] = durability_now;
    SDL_UnlockSpinlock(&durability_lock);
    return picture;
}
void inventory_durability_taken(unsigned picture) {
    SDL_LockSpinlock(&durability_lock);
    durability_shown = durability_sent[picture % 8];
    SDL_UnlockSpinlock(&durability_lock);
}
bool inventory_durability_quick(void) {
    SDL_LockSpinlock(&durability_lock);
    bool quick = durability_shown.quick;
    SDL_UnlockSpinlock(&durability_lock);
    return quick;
}
static DurabilityView durability_view;  // (shown or not: the option at the opening, then the button)

static bool durability_known(void) { return !strcmp(g_game_version, "1.9.0"); }
static bool durability_hidden(void) { return !durability_view_shown(&durability_view); }
void inventory_durability_toggle(void) { durability_view_toggle(&durability_view); }

int inventory_durability(DurabilityLabel *labels) {
    if (durability_hidden()) return 0;
    SDL_LockSpinlock(&durability_lock);
    int n = plat_now_ns() < durability_shown.until ? durability_shown.count : 0;
    if (labels && n) memcpy(labels, durability_shown.labels, n * sizeof *labels);
    SDL_UnlockSpinlock(&durability_lock);
    return n;
}

// How much durability a new one has: generalLife in the game's own actor data, which it keeps in memory. The item list
// (items.h) has it too, but making that list reads and unpacks files and adds every item's name to the menu's fonts,
// which stopped the game for a moment the first time a number was needed (#1967). 0: no number.
static int durability_maximum(Cpu *c, uint64_t name) {
    const char *actor = (const char *)(uintptr_t)name;
    if (!strcmp(actor, "Weapon_Sword_502")) return 0;  // (the One-Hit Obliterator)
    if (!g_site.actor_info || !g_site.actor_info_lookup || !g_site.actor_info_has_tag) return 0;
    uint64_t info = LD64(g_site.actor_info);
    if (!ptr(info)) return 0;
    Cpu look = *c;
    look.sp -= 0x100;
    uint64_t at = look.sp + 0x10;  // (where the game puts the data it found: the whole file, and the actor in it)
    memset((void *)(uintptr_t)at, 0, 16);
    look.x[3] = 0;
    if (!(call(&look, g_site.actor_info_lookup, info, at, name) & 1)) return 0;
    uint64_t file = LD64(at), node = LD64(at + 8);
    if (!ptr(file) || node <= file || !ptr(node) || node - file > UINT32_MAX) return 0;
    // (what the story lends has no number, but the Master Sword does)
    if (strcmp(actor, "Weapon_Sword_070") && call(&look, g_site.actor_info_has_tag, info, at, 0x4850af43u) & 1) return 0;
    Byml b;
    return byml_open(&b, (const uint8_t *)(uintptr_t)file, GUEST_HI - file) ? byml_get_int(&b, node - file, "generalLife", 0) : 0;
}

// The caller holds the pouch lock. Both views refer to the same live records.
static bool durability_read(Cpu *c, uint64_t item, DurabilityLabel *label) {
    if (!ptr(item) || !LD8(item + 0x25)) return false;
    unsigned type = LD32(item + 0x18);
    if (type > 3 || type == 2) return false;
    uint64_t name = LD64(item + 0x30);
    if (!ptr(name) || !memchr((const void *)name, 0, 97)) return false;
    int maximum = durability_maximum(c, name);
    int current = (int32_t)LD32(item + 0x20);
    // Life Up is bit 1, independent of the gold tier bit. Its bonus
    // is in whole points, while the pouch stores wear in hundredths.
    unsigned bonus = (LD32(item + 0x88) & 2) ? LD32(item + 0x80) : 0;
    if (maximum <= 0 || maximum > 100000 || bonus > 100000) return false;
    maximum += bonus;
    if (current < 0) return false;  // (above the maximum is fine: durability moved from another weapon in the game)
    label->alpha = 1;
    label->current = current;
    label->maximum = maximum;
    return true;
}

static _Atomic uint64_t durability_active_until;
bool inventory_durability_active(void) {
    return plat_now_ns() < durability_active_until;
}
// The button's prompt in the inventory: with the option off, only while the numbers are shown (the footer stays the game's)
bool inventory_durability_prompt(void) {
    return inventory_durability_active() && (g_settings.show_durability || !durability_hidden());
}

static void durability_hold(DurabilityHeld *h) {
    h->until = plat_now_ns() + 80000000;
    SDL_LockSpinlock(&durability_lock);
    durability_held = *h;
    if (!h->screen) durability_now.count = 0;
    SDL_UnlockSpinlock(&durability_lock);
}

// The quick selectors, and Quick Replace, which uses the same screen. In the native display order the optional
// unequip cell is -1, and the row slides until the highlighted item is in the middle. The Durability button works in
// Quick Replace only: a quick selector follows the option.
void quick_selector_durability(Cpu *c, uint64_t screen, int count, bool replace, bool bottom) {
    if (!durability_known()) return;
    durability_view_frame(&durability_view, framepace_game_frame(), g_settings.show_durability);
    if (replace) durability_active_until = plat_now_ns() + 80000000;
    if (durability_hidden()) return;
    // (a quick selector fades out the tiles past the second)
    DurabilityHeld held = {.screen = screen, .quick = true, .bottom = bottom, .reach = replace ? 3 : 2};
    for (int i = 0; i < count && count <= 20; i++) {
        held.tiles[i].item = LD64(screen + 0x37c8 + 8 * i);
        durability_read(c, held.tiles[i].item, &held.tiles[i].label);
    }
    durability_hold(&held);
}

static int selector_labels(const DurabilityHeld *held, DurabilityLabel *out) {
    uint64_t screen = held->screen, list = LD64(screen + 0x37a8);
    if (!ptr(list) || list >= GUEST_HI - 0x2d0) return 0;
    int total = (int32_t)LD32(list + 0x2ac), n = 0;
    float row = *(float *)(uintptr_t)(list + 0x2c0);  // (its place now; it goes to the highlighted item over some frames)
    if (!isfinite(row)) return 0;
    for (int i = 0; i < total && total <= 21; i++) {
        // MainShortCut_00 centers 76-unit tiles on a 94-unit pitch, and fades them out from half a tile past the last.
        float x = i * 94 + row, past = (fabsf(x) - held->reach * 94) / 47;
        unsigned index = LD32(screen + 0x3884 + 4 * i);
        if (past >= 1 || index >= 20 || !held->tiles[index].label.maximum ||
            LD64(screen + 0x37c8 + 8 * index) != held->tiles[index].item) continue;
        // Leave the upper-left modifier and lower-right stat uncovered.
        DurabilityLabel d = held->tiles[index].label;
        d.x = x + 6;
        d.y = 128 - (held->bottom ? QUICK_INVENTORY_CHEST_SHIFT : 0);
        d.alpha = past > 0 ? 1 - past : 1;
        out[n++] = d;
    }
    return n;
}

// The three cached pages each own twenty buttons. Use the same
// bounds and pause-screen adjustment as the native cursor hit test.
static int inventory_labels(Cpu *c, const DurabilityHeld *held, DurabilityLabel *out) {
    uint64_t s = held->screen, head = s + 0x88, link = LD64(head + 8);
    int offset = (int32_t)LD32(s + 0x9c), n = 0;
    for (int i = 0; i < 256 && link != head && ptr(link) && n < DURABILITY_LABELS; i++, link = LD64(link + 8)) {
        uint64_t node = link - offset;
        if (!ptr(node)) break;
        uint64_t button = LD64(node + 0x18);
        if (!ptr(button)) continue;
        unsigned slot = LD32(button + 0x44) - 9;
        if (slot >= DURABILITY_LABELS || !held->tiles[slot].label.maximum) continue;
        uint64_t pane = LD64(button + 0x60);
        if (!ptr(pane)) continue;
        float box[4] = {0};
        call(c, held->bounds, (uintptr_t)box, pane, 0);
        float x = (box[0] + box[2]) * .5f, y = (box[1] + box[3]) * .5f;
        if (!isfinite(x) || !isfinite(y) || fabsf(y) > 360) continue;
        DurabilityLabel d = held->tiles[slot].label;
        d.x = x + 5;
        d.y = box[3] + hud_pause_anchor(y, 360) * output_pause_extra_y() - 6;
        // The game fades a sliding page out over the edges of the list, at -570 and 10: a number (24 to each side) goes
        // before it is past them.
        d.alpha = fminf(1, fminf(d.x - 24 + 570, 10 - (d.x + 24)) / 30);
        if (d.alpha > 0) out[n++] = d;
    }
    return n;
}

void inventory_durability_drawn(Cpu *c, uint64_t screen) {
    if (!screen || screen != __atomic_load_n(&durability_held.screen, __ATOMIC_RELAXED)) return;
    SDL_LockSpinlock(&durability_lock);
    DurabilityHeld held = durability_held;
    SDL_UnlockSpinlock(&durability_lock);
    if (screen != held.screen || plat_now_ns() >= held.until) return;
    DurabilitySet set = {.quick = held.quick};
    Cpu scratch = *c;
    scratch.sp -= 0x100;
    set.count = held.quick ? selector_labels(&held, set.labels) : inventory_labels(&scratch, &held, set.labels);
    set.until = plat_now_ns() + 80000000;
    SDL_LockSpinlock(&durability_lock);
    durability_now = set;
    SDL_UnlockSpinlock(&durability_lock);
}

// Keep Rotate anchored on the right. Move the other native guides with
// their hit targets, restoring only translations we still own.
static void durability_guides(Cpu *c, uint64_t screens, bool show) {
    uint64_t info = LD64(screens + 8 * 0x2f), name = ptr(info) ? LD64(info + 0xd0) : 0;
    if (!ptr(name) || strncmp((char *)(uintptr_t)name, "PauseMenuInfo_00", 17)) return;
    if (LD8(info + 0xfe) != 2) return;
    static const char *const slots[] = {"Pa_Guide_00", "Pa_Guide_01", "Pa_Guide_02", "Pa_Guide_03", "Pa_Guide_04"};
    static uint64_t panes[5];
    static float base[5];
    // Pa_Guide_00 is Rotate in the inventory footer.
    for (int i = 1; i < 5; i++) {
        if (!show && !panes[i]) continue;
        uint64_t p = call(c, 0x7000f6f800, info, (uintptr_t)slots[i], 0);
        if (!ptr(p) || p > GUEST_HI - 0x59) continue;
        float *x = (float *)(uintptr_t)(p + 0x30);
        if (panes[i] != p || *x != base[i] - 150) base[i] = *x;
        float target = base[i] - (show ? 150 : 0);
        if (*x != target) {
            *x = target;
            ST8(p + 0x58, LD8(p + 0x58) | 0x10);  // recalculate pane transform
        }
        panes[i] = show ? p : 0;
    }
}

static void durability_tick(Cpu *c, uint64_t bounds) {
    if (!durability_known()) return;
    if (!g_site.pause_state || LD32(g_site.pause_state) != 2 ||
        !g_site.screen_mgr || !g_site.pouch_page_item || !g_site.pouch_page_count ||
        !g_site.pouch_lock || !g_site.pouch_unlock || !bounds) return;
    uint64_t m = LD64(g_site.screen_mgr);
    if (!ptr(m) || LD32(m + 0x28) <= 0x2f) return;
    uint64_t screens = LD64(m + 0x30);
    if (!ptr(screens) || screens > GUEST_HI - 8 * 0x30) return;
    uint64_t s = LD64(screens + 8 * 0x2e);
    Cpu scratch = *c;
    scratch.sp -= 0x100;
    bool open = ptr(s) && s <= GUEST_HI - 0x3a50 && LD8(s + 0xfe) == 2;
    if (open) durability_view_frame(&durability_view, framepace_game_frame(), g_settings.show_durability);
    bool prompt = g_settings.show_durability || !durability_hidden();
    durability_guides(&scratch, screens, prompt && open && !LD32(s + 0x3a48) && !LD32(s + 0x368c));
    if (!open) return;
    uint64_t pouch = LD64(s + 0x3628);
    unsigned page = LD32(s + 0x365c), ring = LD8(s + 0x3a30);
    DurabilityHeld held = {0};
    if (!ptr(pouch) || pouch > GUEST_HI - 0x444a0 || page >= 50 || ring >= 3 ||
        LD32(s + 0x3a48) || LD32(s + 0x368c) > 1) goto hold;
    if (!LD32(s + 0x368c)) durability_active_until = plat_now_ns() + 80000000;  // (1: a page is sliding in)
    if (durability_hidden()) return;
    // A window over the items (Equip / Drop / Cancel: SystemWindow_00) covers them, and the numbers are drawn over it (#1732)
    uint64_t window = LD32(m + 0x28) > 0x39 && screens <= GUEST_HI - 8 * 0x3a ? LD64(screens + 8 * 0x39) : 0;
    if (ptr(window) && window <= GUEST_HI - 0x100 && LD8(window + 0xfe)) goto hold;
    held.screen = s;
    held.bounds = bounds;
    call(&scratch, g_site.pouch_lock, pouch + 0x28, 0, 0);
    // The page shown and the ones beside it, which slide in and out with it
    for (unsigned k = 0; k < 3; k++) {
        unsigned p = page + k - 1, first = (ring + k + 2) % 3 * 20;
        int slots = p < LD32(pouch + 0x44498) ? (int)call(&scratch, g_site.pouch_page_count, pouch, p, 0) : 0;
        for (int i = 0; i < slots && slots <= 20; i++) {
            uint64_t item = call(&scratch, g_site.pouch_page_item, pouch, p, i);
            held.tiles[first + i].item = item;
            durability_read(&scratch, item, &held.tiles[first + i].label);
        }
    }
    call(&scratch, g_site.pouch_unlock, pouch + 0x28, 0, 0);
hold:
    durability_hold(&held);
}

void rt_pc_cursor_manager(Cpu *c, uint64_t activate, uint64_t bounds) {
    extern void rt_equip_set_preview_tick(Cpu *);
    rt_equip_set_preview_tick(c);
    durability_tick(c, bounds);
    // Restore only our one-call confirm pulse. Some screens retain the last action while input is idle.
    if(injected_manager) {
        if(ptr(injected_manager)&&LD32(injected_manager+0x10)==1)ST32(injected_manager+0x10,saved_action);
        injected_manager=0;
    }
    if (!pc_cursor_active()) return;
    sample_pointer();
    if(dlc_screen){dlc_pointer(c);return;}
    if(beast_pointer(c))return;
    if (!quick_wheel_only && !pointer_test() && !position_inside) {
        float keys[2];extern void input_pc_map_axes(float out[2]);input_pc_map_axes(keys);
        if(keys[0]==0&&keys[1]==0)return;
    }
    uint64_t manager=c->x[0];unsigned target=(unsigned)c->x[1];
    if(target>1)return;
    uint64_t control=LD64(manager+0x18+8*target);
    uint64_t screen_mgr=LD64(g_site.screen_mgr);
    if(!ptr(control)||!ptr(screen_mgr))return;
    uint64_t screens=LD64(screen_mgr+0x30),n=LD32(screen_mgr+0x28);
    if(n>0x2d&&ptr(screens))special_diagnostics(c,screens);
    if(!game_over_screen) {
        if(n>0x34&&ptr(screens)&&options_pointer(c,screens,bounds)){hover_leave();return;}
        if(n>0x39&&ptr(screens)&&native_special(c,screens,bounds)){hover_leave();return;}
        if(quantity_pointer(c,screens,n))return;
    }
    if(pointer_keyboard_input){hover_leave();hover_until=0;return;}
    if(!click_pending&&!pointer_test()&&!motion_at)return;
    if(!game_over_screen&&n>0x2e&&ptr(screens)) {
        uint64_t screen=LD64(screens+8*0x2e);
        if(ptr(screen)&&hover_target(c,screen,target)&&
           (quest_scroll(c,screen)||pause_headers(c,screen,screens,n)||pause_guides(c,screen,screens,n)||quest_categories(c,screen))){hover_leave();return;}
    }
    uint64_t hit=0,hit_screen=0;float best=1e30f;bool choices=dialogue_choices(c,screens,n);
    if(shop_screen&&!choices&&shop_pointer(c))return;
    extern uint64_t renderer_present_count(void);
    static bool dumped_screens[256];
    for(unsigned id=0;id<n&&id<256&&ptr(screens);id++) {
        uint64_t screen=LD64(screens+8*id);
        if(!ptr(screen)||LD8(screen+0xfe)!=2)continue;
        if(game_over_screen&&screen!=game_over_screen)continue;
        if(dialogue_active&&choices&&LD64(screen)!=0x7001d4ed48ull)continue;
        if(shop_screen&&!choices&&screen!=shop_screen)continue;
        if(dialogue_active&&!shop_screen&&LD64(screen)!=0x7001d4ed48ull)continue;
        if(!hover_target(c,screen,target))continue;
        bool dump=getenv("SAVAGEWIND_PC_DUMP_UI")&&!dumped_screens[id]&&renderer_present_count()>300;
        uint64_t link_offset=(int32_t)LD32(screen+0x9c);
        uint64_t head=screen+0x88,link=LD64(head+8);
        for(unsigned i=0;link!=head&&ptr(link)&&i<256;i++) {
            uint64_t node=link-link_offset;
            if(!ptr(node))break;
            uint64_t button=LD64(node+0x18),vtable=LD64(node);
            if(!ptr(button)||!ptr(vtable))break;
            {
                uint64_t pane=LD64(button+0x60);
                if(ptr(pane)) {
                    float box[4];
                    call(c,bounds,(uintptr_t)box,pane,0);
                    float dy=hud_pause_anchor((box[1]+box[3])*.5f,360)*output_pause_extra_y();
                    box[1]+=dy;box[3]+=dy;
                    if(dialogue_active&&LD64(screen)==0x7001d4ed48ull) {
                        // Choice arrows use left-origin X, center-origin Y.
                        float shift=dialogue_extra_y();box[1]-=shift;box[3]-=shift;
                        box[0]-=640;box[2]-=640;box[2]=fminf(625,box[0]+255);
                    }
                    // The native "clip" callback clears the active cursor for
                    // an offscreen row. Calling it while scanning every node
                    // repeatedly cancels real focus. Clip without side effects.
                    if(LD64(screen)==0x7001cf9ad8ull&&LD32(screen+0x368c)) {
                        box[0]=fmaxf(box[0],*(float*)(screen+0x367c));
                        box[1]=fmaxf(box[1],*(float*)(screen+0x3680));
                        box[2]=fminf(box[2],*(float*)(screen+0x3684));
                        box[3]=fminf(box[3],*(float*)(screen+0x3688));
                    }
                    if(dump)LOG("[pc-node] screen %x node %llx button %llx rect %.1f %.1f %.1f %.1f\n",id,node,button,box[0],box[1],box[2],box[3]);
                    uint64_t layout=LD64(button+0x20),parent=ptr(layout)?LD64(layout+0x18):0;
                    if(dump&&ptr(layout)) {
                        LOG("[pc-layout] %llx fields %llx %llx %llx %llx\n",layout,LD64(layout+8),LD64(layout+0x10),parent,LD64(layout+0x20));
                        if(ptr(parent)) LOG("[pc-parent] name %.24s pos %.1f %.1f size %.1f %.1f\n",(char*)(parent+0xb8),*(float*)(parent+0x7c),*(float*)(parent+0x8c),*(float*)(parent+0x50),*(float*)(parent+0x54));
                    }
                    // Title buttons use a 20x20 arrow as cursor geometry. The text occupies the rest of its row.
                    if(id==1 && box[2]-box[0]<32 && ptr(parent)) {
                        float x=*(float*)(parent+0x7c),y=*(float*)(parent+0x8c);
                        box[0]=x-25;box[2]=640;box[1]=y-18;box[3]=y+18;
                    }
                    bool eligible=(call(c,LD64(vtable+0x28),node,target,0)&1)!=0;
                    if(dialogue_active&&LD64(screen)==0x7001d4ed48ull&&eligible&&box[0]>200&&box[0]<625&&box[1]>-320&&box[3]<320)choices=true;
                    if(isfinite(box[0])&&isfinite(box[1])&&isfinite(box[2])&&isfinite(box[3])&&
                        point[0]>=box[0]&&point[0]<=box[2]&&point[1]>=box[1]&&point[1]<=box[3]&&
                        eligible) {
                        float dx=point[0]-(box[0]+box[2])*.5f,dy=point[1]-(box[1]+box[3])*.5f;
                        float score=dx*dx+dy*dy;
                        if(score<best){best=score;hit=node;hit_screen=screen;}
                    }
                }
            }
            link=LD64(link+8);
        }
        if(dump)dumped_screens[id]=true;
    }
    if(!hit){
        if(dialogue_active&&!choices&&click_pending){confirm_until=plat_now_ns()+50000000;click_pending=false;}
        if(hover_control==control)hover_leave();return;
    }
    // The game opens the clicked item's window some frames later, and for the item selected by then: a pointer already
    // over another one of that screen had it opened for that one
    if(!click_pending&&!pointer_test()&&hit_screen==click_screen&&plat_now_ns()<click_settle)return;
    // The PC hover is drawn this frame; the game's own highlight may still be playing its transition.
    if(hit&&best<1e29f) {
        uint64_t button=LD64(hit+0x18),pane=LD64(button+0x60);
        if(ptr(pane)&&*(float*)(pane+0x50)>40&&*(float*)(pane+0x50)<150)
            set_hover(*(float*)(pane+0x7c),*(float*)(pane+0x8c),*(float*)(pane+0x50)*.5f);
    }
    bool quest=quest_focus(c,hit_screen,hit);
    if(quest&&LD64(control+0x48)!=hit)call(c,activate,control,hit,0);
    if(!quest&&hover_enter(c,control,hit_screen,hit,activate)) {
        if(getenv("SAVAGEWIND_PC_CURSOR_LOG"))LOG("[pc-hover] node %llx point %.1f %.1f\n",hit,point[0],point[1]);
    }
    if(click_pending) {
        // A list may have rebuilt the manager cursor after hover entered.
        // Confirmation must still target the row under the pointer.
        if(LD64(control+0x48)!=hit)call(c,activate,control,hit,0);
        injected_manager=manager;saved_action=LD32(manager+0x10);
        ST32(manager+0x10,1); // The exact action used by the game's confirm button, processed by its own code next.
        click_pending=false;click_screen=hit_screen;click_settle=plat_now_ns()+250000000;
        if(getenv("SAVAGEWIND_PC_CURSOR_LOG"))LOG("[pc-click] confirm node %llx\n",hit);
    }
}

RT_ON_RESET(pc_cursor_reset) {
    durability_active_until = 0;
    durability_view.opened = false;
    SDL_LockSpinlock(&durability_lock);
    durability_held.screen = 0;
    durability_now.until = durability_shown.until = 0;
    for (int i = 0; i < 8; i++) durability_sent[i].until = 0;
    SDL_UnlockSpinlock(&durability_lock);
    dlc_screen=dlc_back_until=0;dlc_frame=UINT64_MAX;dlc_drag=0;
    quest_scroll_frame=UINT64_MAX;
    beast_frame=UINT64_MAX;beast_rotating=false;beast_hover=-1;
    item_message_active=preview_available=false;item_confirm_until=0;
    dialogue_active=false;shop_screen=game_over_screen=quantity_screen=0;quantity_until=0;quantity_edit=false;quantity_request=-1;
    quantity_hold=0;quantity_repeat_at=0;preview_defaults_saved=false;sound_hover_key=sound_hover_until=0;
    hover_leave();
    options_scroll_valid=false;options_scroll=0;options_keyboard=false;options_page_pending=false;pointer_keyboard_input=false;pointer_gamepad_input=false;pointer_mouse_events=0;options_keyboard_mouse_events=0;options_screen_active=options_rows_active=0;
    active = false; held = false; frame_press = frame_release = frame_held = false;
    quick_wheel_only=false;
    click_pending=false;click_screen=click_settle=0;
    injected_manager=0;
    confirm_until=hover_until=guide_until=0;wheel=0;map_down=false;special_frame=UINT64_MAX;
    rotate_mode=false;rotate_info=rotate_group=0;
    sampled_frame=UINT64_MAX;gesture_down=gesture_dragged=false;
    map_anchor_active=map_picker_seen=map_zoom_anchored=false;map_anchor_deadline=0;
    map_canvas_active=false;map_nav_ns=map_snap_button=0;map_view_valid=false;
    map_sent_valid=map_native_snapped=false;
    presses = releases = last_press = last_release = 0;
}
