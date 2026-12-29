// Host input state only: no game code, assets or window are required.
#include <assert.h>
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#include "../runtime/hle.h"
#undef RT_ON_RESET
#define RT_ON_RESET(fn) static void fn(void)
#include "../runtime/pc_cursor.c"
#include "../runtime/map_strip.c"
#include "../runtime/services/formats.c"
void input_mouse_position(float *x,float *y){(void)x;(void)y;abort();}

Settings g_settings = {.pc_cursor = true};
GameSites g_site;
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void){}
const char *g_game_version="1.9.0";
void rt_equip_set_preview_tick(Cpu *c){(void)c;}
static uint64_t now=1000000000,frame=1;
bool menu_cursor_free(void){return false;}
static bool own_menu;  // Savage Wind's menu is open over the game's
bool menu_input_captured(void){return own_menu;}
uint64_t plat_now_ns(void){return now;}
uint64_t renderer_present_count(void){return frame;}
static bool test_menu_ui=true;
bool framepace_menu_ui(void){return test_menu_ui;}
bool framepace_title_ui(void){return false;}
float output_map_extra_y(void){return 0;}
static float test_shape=1;
float output_view_shape(void){return test_shape;}
static float pause_extra;
float output_pause_extra_y(void){return pause_extra;}
float output_ui_extra_y(void){return 0;}
static bool test_cam_live;
bool input_cam_live(void){return test_cam_live;}
uint64_t framepace_script_frame(uint64_t value){return value;}
uint64_t framepace_game_frame(void){static uint64_t frame;return ++frame;}
void input_pc_escape(bool down){(void)down;abort();}
void input_pc_map_axes(float out[2]){(void)out;abort();}
void input_pc_rotate_motion(float dx,float dy){(void)dx;(void)dy;abort();}
static unsigned actions,refreshes,last_action,scroll_updates,activations,help_updates,native_decides;
static uint64_t activated_node;
static uint64_t quest_screen,quest_widget,quest_control,quest_nodes[2],quest_icons[4];
static uint64_t quest_master;
static uint64_t shop_scroll_test_list;
static unsigned shop_test_pages,last_shop_page;
static unsigned quest_selections,quest_categories_clicked,last_category;
static unsigned page_changes,dlc_pages;
static uint64_t dlc_test_list,wheel_quest_list;
static unsigned quest_view_scrolls;
static float quest_test_origin=784;
static uint64_t quick_test_screen,quick_test_list;
static unsigned quick_test_moves;
static uint64_t navigation;
static uint64_t sensor_test_screen, sensor_test_panel;
static Cpu test_cpu;
Cpu *kernel_current_cpu(void){return &test_cpu;}
uint64_t input_buttons_now(void){return navigation;}
static uint64_t dual_row;
void rt_opt_two_pointer(uint64_t row,unsigned kind){(void)row;(void)kind;}
void rt_opt_wheel_scrolled(void){}
int rt_opt_two_column(uint64_t row){return row==dual_row?0:-1;}
int rt_opt_pointer_kind(uint64_t row){return (int)LD32(row+0x50);}
static int quit_dialog;
int rt_quit_dialog_back(void){return quit_dialog;}
static uint64_t actor_file;  // a small BYML: {generalLife: 40} at 0x40
void guest_call(Cpu *cpu,uint64_t address){
    if(address==0x700108dc0cull){  // the game's actor data: the file and the actor's place in it
        assert(cpu->x[3]==0&&LD64(cpu->x[1])==0);
        if(!strcmp((char*)(uintptr_t)cpu->x[2],"Nobody")){cpu->x[0]=0;return;}
        strcpy((char*)(uintptr_t)(actor_file+0x80),(char*)(uintptr_t)cpu->x[2]);
        ST64(cpu->x[1],actor_file);ST64(cpu->x[1]+8,actor_file+0x40);cpu->x[0]=1;
    }else if(address==0x700108e7a0ull){  // has tag: Important
        assert(LD64(cpu->x[1])==actor_file&&cpu->x[2]==0x4850af43u);
        const char *actor=(char*)(uintptr_t)(actor_file+0x80);
        cpu->x[0]=!strcmp(actor,"Weapon_Sword_070")||!strcmp(actor,"Weapon_Sword_080");
    }
    else if(address==0x7000e30700ull){actions++;last_action=LD32(LD64(cpu->x[0])+0x36c0);}
    else if(address==0x7000e2eed8ull)refreshes++;
    else if(address==0x7000d671d4ull)scroll_updates++;
    else if(address==0x7000d6ea78ull){
        assert(cpu->x[0]==wheel_quest_list&&cpu->x[1]==0);
        float *origin=(float*)(uintptr_t)cpu->x[3];origin[0]=0;origin[1]=-quest_test_origin;
    }
    else if(address==0x7000d6e8e0ull){
        assert(cpu->x[0]==wheel_quest_list&&cpu->x[1]==0);
        float delta;memcpy(&delta,&cpu->v[0],4);quest_view_scrolls++;
        *(float*)(wheel_quest_list+0x2d4)+=delta;
        // Deferred scrolling changes only the target; the game tick moves rows.
        cpu->x[0]=0xdead; // the caller's CPU must be restored
    }
    else if(address==0x7000f6e2c8ull){assert(LD8(cpu->x[0]+0xfc)==1);cpu->x[0]=0;}
    else if(address==0x7000f57da8ull){
        activations++;activated_node=cpu->x[1];ST64(cpu->x[0]+0x48,cpu->x[1]);
        uint64_t owner=LD64(cpu->x[1]+0x20);ST64(owner+0xe0,cpu->x[1]);
        *(float*)(owner+0x3628+0x30)=90;cpu->x[19]=0xdead;
    }else if(address==0x7000e3047cull){
        help_updates++;ST64(cpu->x[0]+0x36c8,LD64(LD64(cpu->x[0]+0x36b8)));
    }else if(address==0x7000123400ull){assert(cpu->x[1]==1);cpu->x[0]=0;}
    else if(address==0x7000d6d710ull){
        // The detail list precedes the real row list in the screen registry.
        cpu->x[0]=cpu->x[0]!=quest_widget?UINT32_MAX:
            cpu->x[1]==quest_nodes[0]?0:cpu->x[1]==quest_nodes[1]?1:UINT32_MAX;
    }else if(address==0x7000d6c54cull){
        if(dlc_test_list&&cpu->x[0]==dlc_test_list){dlc_pages++;ST32(dlc_test_list+0x2dc,cpu->x[1]);return;}
        if(shop_scroll_test_list&&cpu->x[0]==shop_scroll_test_list){shop_test_pages++;last_shop_page=(unsigned)cpu->x[1];cpu->x[0]=0;return;}
        assert(quick_test_list&&cpu->x[0]==quick_test_list&&cpu->x[1]<3);quick_test_moves++;
    }else if(address==0x7000e2785cull){
        assert(cpu->x[0]==quick_test_screen&&cpu->x[1]<3);
        ST32(quick_test_screen+0x387c,LD32(quick_test_screen+0x3884+4*cpu->x[1]));
    }
    else if(address==0x7000d6c870ull){
        assert(cpu->x[0]==quest_widget&&cpu->x[1]<2);
        unsigned index=(unsigned)cpu->x[1];quest_selections++;
        ST32(quest_widget+0x30c,index);ST32(quest_widget+0x310,index);
        // Leave the manager unchanged: the hook must also reconcile visible
        // focus when a native list's router has not applied it yet.
    }else if(address==0x7000f6f800ull){
        if(sensor_test_screen&&cpu->x[0]==sensor_test_screen) {
            assert(!strcmp((char*)(uintptr_t)cpu->x[1],"Pa_SensorBox_00"));
            cpu->x[0]=sensor_test_panel;return;
        }
        unsigned category;assert(cpu->x[0]==quest_screen);
        assert(sscanf((char*)(uintptr_t)cpu->x[1],"Pa_ChallengeCategory_%u",&category)==1&&category<4);
        cpu->x[0]=quest_icons[category];
    }else if(address==0x7000d6c5c4ull){abort();} // Immediate rebuilding is unsafe inside the manager hook.
    else if(address==0x7000d6c244ull){
        assert(cpu->x[0]==quest_master&&cpu->x[1]==0);
        quest_categories_clicked++;last_category=(unsigned)cpu->x[2];cpu->x[19]=0xdead;
    }else if(address==0x7000d6c9b0ull){
        assert(cpu->x[0]==quest_widget&&cpu->x[1]==0&&cpu->x[2]==last_category);
    }else if(address==0x7000123404ull){
        assert(options_box(cpu->x[1],(float*)(uintptr_t)cpu->x[0]));
    }else if(address==0x7001403a88ull){
        assert(cpu->x[0]==quest_screen+0x178&&cpu->x[1]==0x7001e2f4a8ull);page_changes++;
    }else if(address==0x7000123408ull){abort();} // Native clipping mutates focus; never scan through it.
    else if(address==0x700012340cull){cpu->x[0]=1;}
    else if(address==0x7000123410ull){native_decides++;}
    else if(address==0x70013f59f8ull){assert(cpu->x[0]==quantity_screen);}
    else abort();
}

// Show Equipment Durability (#1967): a new one's durability comes from the game's own data, without the item list. In the
// quick selectors the numbers are there from the first frame, slide with the tiles, and each picture shows the ones made
// with it.
static void durability_numbers(uint64_t base) {
    static const char *const names[]={"Weapon_Sword_001","Weapon_Sword_070","Weapon_Sword_080","Weapon_Sword_502","Nobody","Weapon_Sword_002"};
    uint64_t screen=base,list=base+0x3a00,file=actor_file=base+0x3e00;
    memset((void*)(uintptr_t)base,0,0x5000);
    memcpy((void*)(uintptr_t)file,"YB\2\0",4);ST32(file+4,0x10);ST32(file+12,0x40);
    ST32(file+0x10,1u<<8|0xc2);ST32(file+0x14,0xc);ST32(file+0x18,0x18);strcpy((char*)(uintptr_t)(file+0x1c),"generalLife");
    ST32(file+0x40,1u<<8|BYML_DICT);ST32(file+0x44,(uint32_t)BYML_INT<<24);ST32(file+0x48,40);
    g_site.actor_info=base+0x3f80;ST64(base+0x3f80,base+0x3f00);
    g_site.actor_info_lookup=0x700108dc0cull;g_site.actor_info_has_tag=0x700108e7a0ull;
    ST64(screen+0x37a8,list);ST32(screen+0x3884,UINT32_MAX);ST32(list+0x2ac,7);
    for(unsigned i=0;i<6;i++) {
        uint64_t item=base+0x4000+0x100*i,name=item+0x90;
        strcpy((char*)(uintptr_t)name,names[i]);
        ST32(item+0x20,1000+i);ST8(item+0x25,1);ST64(item+0x30,name);
        ST64(screen+0x37c8+8*i,item);ST32(screen+0x3888+4*i,i);
    }
    Cpu cpu={0};cpu.sp=base+0x4f00;
    static const int maxima[]={40,40,0,0,0,40};
    for(unsigned i=0;i<6;i++)assert(durability_maximum(&cpu,base+0x4090+0x100*i)==maxima[i]);
    DurabilityLabel l[DURABILITY_LABELS];
    g_settings.show_durability=true;
    // the first item in the middle; the lent sword, the One-Hit Obliterator and what the game doesn't know have no number
    float *row=(float*)(uintptr_t)(list+0x2c0);*row=-94;
    quick_selector_durability(&cpu,screen,6,false,false);inventory_durability_drawn(&cpu,screen);
    unsigned first=inventory_durability_sent();
    // the next one is chosen: the game moves the tiles after the numbers are read, and draws them after that
    quick_selector_durability(&cpu,screen,6,false,false);*row=-112.8f;
    inventory_durability_drawn(&cpu,screen+8);inventory_durability_drawn(&cpu,screen);
    unsigned second=inventory_durability_sent();
    inventory_durability_taken(first);
    assert(inventory_durability(l)==2&&inventory_durability_quick());
    assert(l[0].x==6&&l[0].current==1000&&l[0].maximum==40&&l[1].x==100&&l[1].current==1001&&l[1].alpha==1);
    inventory_durability_taken(second);
    assert(inventory_durability(l)==2&&fabsf(l[0].x+12.8f)<.01f&&fabsf(l[1].x-81.2f)<.01f);
    // a tile sliding in at the end of the row: its number fades in with it
    *row=-6*94+2*94+23.5f;
    inventory_durability_drawn(&cpu,screen);inventory_durability_taken(inventory_durability_sent());
    assert(inventory_durability(l)==2&&l[0].current==1001&&l[0].alpha==1&&l[1].current==1005&&fabsf(l[1].alpha-.5f)<.01f);
    // another item in the place of the one that was read, or a row that makes no sense: no number
    ST64(screen+0x37c8+8*5,base+0x4100);
    inventory_durability_drawn(&cpu,screen);inventory_durability_taken(inventory_durability_sent());
    assert(inventory_durability(l)==1);
    *row=NAN;
    inventory_durability_drawn(&cpu,screen);inventory_durability_taken(inventory_durability_sent());
    assert(!inventory_durability(l));
    g_settings.show_durability=false;memset((void*)(uintptr_t)base,0,0x5000);
}

int main(void) {
    g_settings.hud_edges=true;test_shape=.9f;
    assert(fabsf(dialogue_extra_y()-40)<.001f);
    test_shape=1;assert(dialogue_extra_y()==0);
    test_shape=1.3f;assert(dialogue_extra_y()==0);
    test_shape=.9f;g_settings.hud_edges=false;assert(dialogue_extra_y()==0);test_shape=1;
    void *memory;
#ifdef _WIN32
    memory=VirtualAlloc((void*)GUEST_LO,65536,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
#else
    memory=mmap((void*)GUEST_LO,65536,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
#endif
    assert(memory==(void*)GUEST_LO);
    durability_numbers(GUEST_LO+0x100);
    uint64_t screen=GUEST_LO+0x100,rows=GUEST_LO+0x500,row=GUEST_LO+0x600;
    uint64_t table=GUEST_LO+0x800,entries=GUEST_LO+0x900,button=GUEST_LO+0xa00;
    g_site.opt_screen_rows=0x36b0;g_site.opt_table=table;
    ST8(screen+0xfe,2);ST32(screen+0x36b0,1);ST64(screen+0x36b8,rows);ST64(rows,row);
    ST32(table,1);ST64(table+8,entries);ST32(row+0x50,0);
    active=true;focused=true;sampled_frame=frame;

    uint64_t view=screen+0x3628;
    *(float*)(view+0x28)=450;*(float*)(view+0x40)=-170;*(float*)(view+0x48)=190;
    ST64(screen+0x36c8,123);point[1]=300;
    wheel=-1;pc_cursor_options_tick(screen);
    assert(*(float*)(view+0x2c)==50&&*(float*)(view+0x30)==50);
    assert(pc_cursor_buttons(0)==0&&LD64(screen+0x36c8)==123&&scroll_updates==1);
    wheel=-3;pc_cursor_options_tick(screen);assert(*(float*)(view+0x30)==90);
    wheel=10;pc_cursor_options_tick(screen);assert(*(float*)(view+0x30)==0);
    navigation=1ull<<15;pc_cursor_options_tick(screen);assert(!options_scroll_valid);navigation=0;

    // The persistent setting gates both click and wheel pulses immediately.
    g_settings.pc_cursor=false;assert(pc_cursor_buttons(0)==0);
    wheel=2;pc_cursor_options_tick(screen);assert(wheel==2);
    g_settings.pc_cursor=true;wheel=0;

    float box[4]={0,0,200,40};Cpu cpu={0};ST64(row,screen);
    ST32(screen+0x36c0,3);ST8(row+0x54,0);
    point[0]=50;options_click(&cpu,screen,row,0,box);assert(actions==1&&refreshes==1&&last_action==0);
    assert(LD32(screen+0x36c0)==3&&LD64(screen+0x36c8)==row);
    ST8(row+0x54,1);options_click(&cpu,screen,row,0,box);assert(actions==1);
    point[0]=150;options_click(&cpu,screen,row,0,box);assert(actions==2);
    point[0]=10;options_click(&cpu,screen,row,1,box);assert(last_action==1);
    point[0]=190;options_click(&cpu,screen,row,1,box);assert(last_action==2);
    point[0]=100;options_click(&cpu,screen,row,1,box);assert(last_action==0);
    options_click(&cpu,screen,row,2,box);assert(actions==6&&refreshes==6);
    // Native row rectangles come from the complete affine transform, at any window resolution.
    uint64_t pane=GUEST_LO+0xb00;ST64(row+0x18,button);ST64(button+0x60,pane);
    *(float*)(pane+0x50)=276;*(float*)(pane+0x54)=40;
    *(float*)(pane+0x70)=*(float*)(pane+0x84)=1;
    *(float*)(pane+0x7c)=130;*(float*)(pane+0x8c)=200;
    ST8(row+0x54,0);position_inside=true;point[0]=100;point[1]=200;
    pc_cursor_options_tick(screen);assert(LD64(screen+0x36c8)==row);
    assert(!pc_cursor_hover_box(box)); // Options never draws a competing PC focus rectangle.
    // The screen reports cursor type 1 but its native resolver chooses
    // manager slot 0. Type and array index must not be confused.
    uint64_t ui=GUEST_LO+0x4000,manager=GUEST_LO+0x5000,control=GUEST_LO+0x5300,node=GUEST_LO+0x5500;
    ST64(screen+0x28,ui);ST64(ui+0xb18,manager);ST64(manager+0x18,control);ST8(screen+0xfc,1);
    ST32(screen+0x9c,0x40);ST64(screen+0x90,node+0x40);ST64(node+0x48,screen+0x88);
    ST64(node+0x18,button);ST64(node+0x20,screen);ST64(screen+0x36c8,0);
    test_cpu.x[19]=42;*(float*)(view+0x2c)=25;options_scroll_valid=false;
    pc_cursor_options_tick(screen);
    assert(activations==1&&activated_node==node&&test_cpu.x[19]==42&&help_updates==1);
    assert(LD64(screen+0xe0)==node&&LD64(screen+0x36c8)==row);
    assert(*(float*)(view+0x2c)==25&&*(float*)(view+0x30)==25&&!pc_cursor_hover_box(box));
    pc_cursor_options_tick(screen);assert(activations==1);
    // Navigation owns the shared highlight until new mouse input; no stale overlay.
    ST64(control+0x48,0);navigation=1ull<<15;
    pc_cursor_options_tick(screen);navigation=0;
    pc_cursor_options_tick(screen);assert(activations==1&&!pc_cursor_hover_box(box));
    point[0]+=2;pc_cursor_options_tick(screen);assert(activations==2);
    click_pending=true;pc_cursor_options_tick(screen);assert(!click_pending&&actions==7);
    // Native Options can capture Npad input: keyboard ownership still has
    // to work when input_buttons_now() reports zero, including after key-up.
    ST64(control+0x48,0);navigation=0;
    SDL_Event event={0};event.type=SDL_EVENT_KEY_DOWN;event.key.scancode=SDL_SCANCODE_DOWN;
    assert(!pc_cursor_event(&event));pc_cursor_options_tick(screen);assert(activations==2);
    event.type=SDL_EVENT_KEY_UP;assert(!pc_cursor_event(&event));
    pc_cursor_options_tick(screen);assert(activations==2);
    event.type=SDL_EVENT_MOUSE_MOTION;event.motion.xrel=1;
    assert(pc_cursor_event(&event));pc_cursor_options_tick(screen);assert(activations==3);
    // A page rebuild may reuse both guest pointers. Its old long-list offset
    // must not displace a shorter parent page, even while keyboard owns focus.
    event.type=SDL_EVENT_KEY_DOWN;assert(!pc_cursor_event(&event));
    options_scroll_valid=true;options_scroll=900;
    *(float*)(view+0x2c)=*(float*)(view+0x30)=900;
    pc_cursor_options_page_changed();unsigned updates=scroll_updates;
    pc_cursor_options_tick(screen);
    assert(*(float*)(view+0x2c)==0&&*(float*)(view+0x30)==0);
    assert(!options_scroll_valid&&scroll_updates==updates+1&&activations==3);
    // Mouse reclaim on click does not require moving the stationary pointer.
    event.type=SDL_EVENT_MOUSE_BUTTON_DOWN;event.button.button=SDL_BUTTON_LEFT;
    assert(pc_cursor_event(&event));ST64(control+0x48,0);pc_cursor_options_tick(screen);assert(activations==4);
    g_settings.pc_cursor=false;click_pending=true;pc_cursor_options_tick(screen);assert(click_pending&&actions==7);
    // A dual row has two disjoint native hit panes. The label and gap are not buttons.
    uint64_t key_button=GUEST_LO+0xc00,key_pane=GUEST_LO+0xd00;
    uint64_t pad_button=GUEST_LO+0xe00,pad_pane=GUEST_LO+0xf00;
    dual_row=row;ST32(row+0x50,2);ST64(row+0x20,key_button);ST64(row+0x28,pad_button);
    ST64(key_button+0x60,key_pane);ST64(pad_button+0x60,pad_pane);
    for(unsigned col=0;col<2;col++) {
        uint64_t p=col?pad_pane:key_pane;
        *(float*)(p+0x50)=120;*(float*)(p+0x54)=40;
        *(float*)(p+0x70)=*(float*)(p+0x84)=1;
        *(float*)(p+0x7c)=col?200:50;*(float*)(p+0x8c)=200;
    }
    unsigned cell=99;point[1]=200;point[0]=50;
    assert(options_row_at(screen,box,&cell)==row&&cell==1);
    point[0]=200;assert(options_row_at(screen,box,&cell)==row&&cell==2);
    unsigned action_count=actions;
    point[0]=125;assert(!options_row_at(screen,box,&cell));
    point[0]=-100;assert(!options_row_at(screen,box,&cell));
    uint64_t cell_vt=GUEST_LO+0x1600;
    ST64(key_button,cell_vt);ST64(cell_vt+0x38,0x7000123410ull);
    point[0]=0;options_click(&cpu,screen,row,1,box);
    assert(actions==action_count&&native_decides==1); // the native button animates before its confirmed callback
    dual_row=0;ST32(row+0x50,0);
    uint64_t router=GUEST_LO+0x5900,router_vt=GUEST_LO+0x5a00;
    ST64(ui+0x48,router);ST64(router,router_vt);ST64(router_vt+0x28,0x7000123400ull);
    assert(hover_target(&cpu,screen,0)&&!hover_target(&cpu,screen,1));
    // Generic hover callbacks run only on entering a different element.
    g_settings.pc_cursor=true;unsigned before=activations;hover_leave();ST64(control+0x48,0);
    assert(hover_enter(&cpu,control,screen,node,0x7000f57da8));
    for(int i=0;i<120;i++){ST64(control+0x48,0);assert(!hover_enter(&cpu,control,screen,node,0x7000f57da8));}
    assert(activations==before+1);
    uint64_t other=GUEST_LO+0x5800;ST64(other+0x20,screen);
    assert(hover_enter(&cpu,control,screen,other,0x7000f57da8));assert(activations==before+2);
    ST64(control+0x48,0);
    assert(!hover_enter(&cpu,control,screen,other,0x7000f57da8));assert(activations==before+2);
    hover_leave();ST64(control+0x48,0);
    assert(hover_enter(&cpu,control,screen,node,0x7000f57da8));assert(activations==before+3);
    // Adventure Log must change the virtualized list itself, not just cache a
    // hover node while the list keeps restoring the previous keyboard row.
    uint64_t quest=GUEST_LO+0x6000;quest_widget=GUEST_LO+0x6400;
    quest_screen=screen;quest_control=control;quest_nodes[0]=node;quest_nodes[1]=other;
    ST64(screen,0x7001cf9ad8ull);ST64(screen+0x3bb0,quest);ST64(quest,0x7001ce1a30ull);
    // A real pause screen registers detail, quest and memory lists separately.
    // quest+0x300 is the detail list and does not own quest row nodes.
    uint64_t auxiliary=GUEST_LO+0xb000;quest_master=auxiliary;
    ST64(quest+0x300,auxiliary);ST64(auxiliary,0x7001cdbb58ull);
    ST32(screen+0x388,3);ST64(screen+0x390,screen+0x398);
    ST64(screen+0x398,auxiliary);ST64(screen+0x3a0,quest_widget);
    ST64(quest_widget,0x7001cdbb58ull);ST32(quest_widget+0x30c,1);ST32(quest_widget+0x310,1);
    ST32(quest_widget+0x2dc,0); // All visible items are on the same scroll page.
    ST32(screen+0x3a48,2);ST32(screen+0x3a4c,2);
    for(unsigned i=0;i<6;i++)((float*)(uintptr_t)(quest_widget+0x2c0))[i]=i*5.f;
    float quest_view[6];memcpy(quest_view,(void*)(uintptr_t)(quest_widget+0x2c0),sizeof quest_view);
    assert(quest_focus(&cpu,screen,node));assert(quest_selections==1);
    assert(LD32(quest_widget+0x30c)==0&&LD32(quest_widget+0x310)==0);
    assert(memcmp(quest_view,(void*)(uintptr_t)(quest_widget+0x2c0),sizeof quest_view)==0);
    for(int i=0;i<120;i++)assert(quest_focus(&cpu,screen,node));
    assert(quest_selections==1); // No repeated selection/sound while resting.
    assert(quest_focus(&cpu,screen,other)&&quest_selections==2);
    assert(LD32(quest_widget+0x2dc)==0); // Moving focus never changes that page.
    assert(!quest_focus(&cpu,screen,GUEST_LO+0x7770)); // Other inventory buttons are untouched.
    // Category icons dispatch their real list action; locked categories do not.
    uint64_t columns=GUEST_LO+0x6900;ST64(quest_master+0x290,columns);ST32(quest_master+0x288,4);
    for(unsigned i=0;i<4;i++) {
        uint64_t column=GUEST_LO+0x7000+0x400*i;quest_icons[i]=GUEST_LO+0x6a00+0x100*i;
        ST64(columns+8*i,column);ST32(column+0x29c,3);ST32(column+0x2f4,1);ST32(quest+0x30c+4*i,0);
        uint64_t icon=quest_icons[i];*(float*)(icon+0x50)=50;*(float*)(icon+0x54)=50;
        *(float*)(icon+0x70)=*(float*)(icon+0x84)=1;
        *(float*)(icon+0x7c)=-347+58.f*i;*(float*)(icon+0x8c)=191;
        uint64_t ni=GUEST_LO+0xa000+0x100*i,bi=ni+0x60,layout=ni+0xb0;
        uint64_t parent=GUEST_LO+0xd000+0x100*i;
        ST64(ni+0x18,bi);ST64(bi+0x20,layout);ST64(layout+0x18,parent);ST64(bi+0x60,icon);
        // The oversized containing layout must not swallow neighboring icons.
        snprintf((char*)(uintptr_t)(parent+0xb8),40,"Pa_ChallengeCategory_%02u",i);
        *(float*)(parent+0x50)=211.2f;*(float*)(parent+0x54)=126;
        ST64(ni+0x48,i==3?screen+0x88:ni+0x140);
    }
    ST64(screen+0x90,GUEST_LO+0xa040);ST32(screen+0x9c,0x40);
    point[1]=191;cpu.x[19]=42;
    for(unsigned i=0;i<4;i++) {
        ST32(quest_master+0x2e8,(i+1)%4);
        point[0]=-347+58.f*i;click_pending=true;
        assert(quest_categories(&cpu,screen)&&!click_pending&&last_category==i&&cpu.x[19]==42);
    }
    assert(quest_categories_clicked==4);ST8(LD64(columns+8)+0x38d,1);
    point[0]=-289;click_pending=true;assert(quest_categories(&cpu,screen)&&!click_pending);
    assert(quest_categories_clicked==4);
    // Ability Controls uses the same native list registry, not a quest widget.
    ST64(screen,0x7001ceb808ull);ST32(quest_widget+0x30c,1);ST32(quest_widget+0x310,1);
    assert(quest_focus(&cpu,screen,node)&&quest_selections==3);
    for(int i=0;i<120;i++)assert(quest_focus(&cpu,screen,node));
    assert(quest_selections==3);ST64(screen,0x7001cf9ad8ull);
    // Exercise the actual manager hook and SDL ownership, including a mouse
    // left stationary for more than the former 300 ms cutoff.
#ifdef _WIN32
    void *vt_memory=VirtualAlloc((void*)0x7001cf0000ull,65536,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
#else
    void *vt_memory=mmap((void*)0x7001cf0000ull,65536,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
#endif
    assert(vt_memory==(void*)0x7001cf0000ull);ST64(0x7001cf9ad8ull+0x38,0x7000123408ull);
    uint64_t sm=GUEST_LO+0x9000,sa=GUEST_LO+0x9400,nvt=GUEST_LO+0x9800;
    g_site.screen_mgr=GUEST_LO+0x9900;ST64(g_site.screen_mgr,sm);ST32(sm+0x28,0x2f);ST64(sm+0x30,sa);
    ST64(sa+8*0x2e,screen);ST64(node,nvt);ST64(nvt+0x28,0x700012340cull);
    ST64(screen+0x90,node+0x40);ST64(node+0x48,screen+0x88);
    point[0]=100;point[1]=200;click_pending=false;navigation=0;g_settings.pc_cursor=true;
    ST32(quest_widget+0x30c,1);ST32(quest_widget+0x310,1);ST64(control+0x48,other);ST64(screen+0xe0,other);
    cpu.x[0]=manager;cpu.x[1]=0;
    event.type=SDL_EVENT_KEY_DOWN;assert(!pc_cursor_event(&event));
    rt_pc_cursor_manager(&cpu,0x7000f57da8,0x7000123404);assert(quest_selections==3);
    assert(pc_cursor_hide_system());
    event.type=SDL_EVENT_KEY_UP;assert(!pc_cursor_event(&event));
    rt_pc_cursor_manager(&cpu,0x7000f57da8,0x7000123404);assert(quest_selections==3);
    event.type=SDL_EVENT_MOUSE_MOTION;event.motion.xrel=1;assert(pc_cursor_event(&event));
    now+=1000000000;rt_pc_cursor_manager(&cpu,0x7000f57da8,0x7000123404);
    assert(!pc_cursor_hide_system());
    assert(quest_selections==4&&LD64(screen+0xe0)==node);
    for(int i=0;i<120;i++){now+=16666667;rt_pc_cursor_manager(&cpu,0x7000f57da8,0x7000123404);}
    assert(quest_selections==4&&LD64(control+0x48)==node);
    // Header hit areas use actual transformed text panes and the normal page
    // transition. Modal submenus must retain input over the paused screen.
    uint64_t header=GUEST_LO+0xc000,layout=GUEST_LO+0xc400,root=GUEST_LO+0xc800;
    uint64_t left=GUEST_LO+0xcc00,right=GUEST_LO+0xce00;
    ST64(header+0x30,layout);ST64(layout+0x18,root);ST8(header+0xfe,2);
    ST64(root+0x28,left+8);ST64(left+0x10,right+8);ST64(right+0x10,root+0x20);
    ST64(left+0x28,left+0x20);ST64(right+0x28,right+0x20);
    strcpy((char*)(uintptr_t)(left+0xb8),"T_LeftText_00");
    strcpy((char*)(uintptr_t)(right+0xb8),"T_RightText_00");
    for(unsigned i=0;i<2;i++) {
        uint64_t p=i?right:left;*(float*)(p+0x50)=130;*(float*)(p+0x54)=23;
        *(float*)(p+0x70)=*(float*)(p+0x84)=1;*(float*)(p+0x7c)=i?150:-150;*(float*)(p+0x8c)=287;
    }
    ST64(sa+8*0x2f,header);point[1]=287;
    for(unsigned tall=0;tall<2;tall++) {
        pause_extra=tall?40:0;point[1]=287+pause_extra;
        for(unsigned current=0;current<3;current++)for(unsigned side=0;side<2;side++) {
            ST32(screen+0x3a48,current);ST32(screen+0x3a4c,current);
            point[0]=side?150:-150;click_pending=true;
            bool possible=!(current==1&&side==1)&&!(current==2&&side==0);
            unsigned before=page_changes;
            assert(pause_headers(&cpu,screen,sa,0x45)==possible);
            assert(page_changes==before+possible&&click_pending==!possible);
            if(possible)assert(LD32(screen+0x3a4c)==(current==0?(side?1:2):0));
        }
    }
    pause_extra=0;
    ST64(sa+8*0x37,header);click_pending=true;
    assert(!pause_headers(&cpu,screen,sa,0x45)&&click_pending);
    // Responses on the other cursor channel must still block text advance.
    dialogue_active=true;ST64(header,0x7001d4ed48ull);ST64(sa+8*0x4a,header);
    ST64(header+0x90,node+0x40);ST32(header+0x9c,0x40);ST64(node+0x48,header+0x88);
    *(float*)(pane+0x7c)=950;*(float*)(pane+0x8c)=-133;
    *(float*)(pane+0x50)=*(float*)(pane+0x54)=50;
    *(float*)(pane+0x70)=*(float*)(pane+0x84)=1;*(float*)(pane+0x74)=*(float*)(pane+0x80)=0;
    assert(dialogue_choices(&cpu,sa,0x4b));
    ST8(header+0xfe,0);assert(!dialogue_choices(&cpu,sa,0x4b));dialogue_active=false;
    // Real NPCs use MessageDialog at 4a, not the spirit-orb screen at 1a.
    // Detect the screen type independently of its registry position.
    g_site.pause_state=GUEST_LO+0x9980;ST32(g_site.pause_state,0);
    ST32(sm+0x28,0x4b);ST8(header+0xfe,2);
    pc_cursor_frame();assert(dialogue_active&&pc_cursor_active());
    own_menu=true;pc_cursor_frame();assert(!pc_cursor_active());  // the mouse is that menu's, #1710
    own_menu=false;pc_cursor_frame();assert(dialogue_active&&pc_cursor_active());
    ST64(sa+8*0x4a,0);ST64(sa+8*0x49,header);
    pc_cursor_frame();assert(dialogue_active);
    ST64(header,0x7001ce59b8ull);pc_cursor_frame();assert(!dialogue_active);
    ST64(header,0x7001d4ed48ull);pc_cursor_frame();assert(dialogue_active);
    // With no response buttons, one release advances text through the ordinary
    // confirm button. Holding the mouse does not generate repeated clicks.
    ST64(header+0x90,header+0x88);click_pending=true;click_deadline=now+100000000;
    pointer_keyboard_input=false;motion_at=now;cpu.x[0]=manager;cpu.x[1]=0;
    rt_pc_cursor_manager(&cpu,0x7000f57da8,0x7000123404);
    assert(!click_pending&&(pc_cursor_buttons(0)&1));
    now+=60000000;assert(!(pc_cursor_buttons(0)&1));
    // Fast affects only the active conversation's text, with no injected B.
    g_settings.text_speed = TEXT_SPEED_FAST;
    ST8(header+0xfe,2); ST64(header+0x318,pane); ST64(header+0x320,root);
    pc_cursor_frame(); assert(dialogue_active);
    assert(rt_dialogue_fast(pane) && rt_dialogue_fast(root));
    assert(!rt_dialogue_fast(button) && !rt_dialogue_fast(0));
    assert(!(pc_cursor_buttons(0) & 2));
    ST64(header+0x90,node+0x40); pc_cursor_frame();
    assert(rt_dialogue_fast(pane) && !(pc_cursor_buttons(0) & 2));
    // Pointer mode must yield to a live camera, but Fast text still applies.
    test_cam_live=true; pc_cursor_frame();
    assert(!dialogue_active && rt_dialogue_fast(pane));
    assert(!rt_dialogue_fast(button));
    test_cam_live=false; pc_cursor_frame(); assert(dialogue_active);
    ST8(header+0xfe,0); pc_cursor_frame(); assert(!rt_dialogue_fast(pane));
    ST8(header+0xfe,2); ST64(header+0x90,header+0x88); pc_cursor_frame();
    // Instant uses the native reveal path and never injects a button press.
    g_settings.text_speed = TEXT_SPEED_INSTANT;
    pc_cursor_reset();
    ST8(header+0xfe,2); pc_cursor_frame(); assert(dialogue_active);
    assert(rt_dialogue_instant());
    assert(!(pc_cursor_buttons(0) & 3));
    now += 120000000;
    assert(!(pc_cursor_buttons(0) & 3));
    ST64(header+0x90,node+0x40); pc_cursor_frame();
    assert(!(pc_cursor_buttons(0) & 3));
    g_settings.text_speed = TEXT_SPEED_NORMAL;
    assert(!rt_dialogue_instant());
    ST8(header+0xfe,0);pc_cursor_frame();assert(!dialogue_active);
    // Preview gestures must never inject ZL or directional buttons.
    held=true;pointer_keyboard_input=false;
    assert(pc_cursor_buttons(0)==0);
    // Quantity controls only update the native number, never the purchase.
    uint64_t qtyroot=GUEST_LO+0xd200,minus=GUEST_LO+0xd400,plus=GUEST_LO+0xd600;
    ST64(pane+0x18,qtyroot);ST64(qtyroot+0x28,minus+8);
    ST64(minus+0x10,plus+8);ST64(plus+0x10,qtyroot+0x20);
    ST64(minus+0x28,minus+0x20);ST64(plus+0x28,plus+0x20);
    strcpy((char*)(uintptr_t)(minus+0xb8),"Pa_ArrowL_00");
    strcpy((char*)(uintptr_t)(plus+0xb8),"Pa_ArrowR_00");
    *(float*)(minus+0x7c)=358;*(float*)(plus+0x7c)=442;
    ST64(header,0x7001d4ed48ull);ST8(header+0xfe,2);ST64(sa+8*0x49,header);
    ST32(header+0x750,56);ST32(header+0x754,1);ST64(header+0x650,pane);
    *(float*)(pane+0x7c)=400;*(float*)(pane+0x8c)=-157;
    dialogue_active=true;quantity_until=0;point[0]=400;point[1]=-157;click_pending=true;
    unsigned old_actions=actions;
    assert(quantity_pointer(&cpu,sa,0x4b)&&quantity_edit&&!click_pending);
    event.type=SDL_EVENT_KEY_DOWN;event.key.scancode=SDL_SCANCODE_9;
    assert(pc_cursor_event(&event));assert(pc_cursor_event(&event));
    assert(quantity_request==56);quantity_pointer(&cpu,sa,0x4b);
    assert(LD32(header+0x754)==56&&actions==old_actions);
    point[0]=358;click_pending=true;quantity_pointer(&cpu,sa,0x4b);
    assert(LD32(header+0x754)==55&&!quantity_edit&&actions==old_actions);
    ST32(header+0x754,1);click_pending=true;quantity_pointer(&cpu,sa,0x4b);
    assert(LD32(header+0x754)==1&&actions==old_actions);
    // Holding an actual native arrow repeats after its delay and stops exactly
    // on release; the release must not add a second click or confirm a purchase.
    point[0]=442;gesture_down=true;frame_press=true;frame_release=false;
    quantity_pointer(&cpu,sa,0x4b);assert(LD32(header+0x754)==2);
    frame_press=false;now+=200000000;quantity_pointer(&cpu,sa,0x4b);
    assert(LD32(header+0x754)==2);
    now+=160000000;quantity_pointer(&cpu,sa,0x4b);assert(LD32(header+0x754)==3);
    now+=70000000;quantity_pointer(&cpu,sa,0x4b);assert(LD32(header+0x754)==4);
    gesture_down=false;frame_release=true;click_pending=true;
    quantity_pointer(&cpu,sa,0x4b);assert(LD32(header+0x754)==4&&!click_pending&&!quantity_hold);
    frame_release=false;now+=70000000;quantity_pointer(&cpu,sa,0x4b);
    assert(LD32(header+0x754)==4&&actions==old_actions);
    assert(*(float*)(plus+0x48)>1.f&&*(float*)(minus+0x48)==1.f);
    point[0]=358;gesture_down=true;frame_press=true;
    quantity_pointer(&cpu,sa,0x4b);assert(LD32(header+0x754)==3);
    frame_press=false;now+=350000000;quantity_pointer(&cpu,sa,0x4b);
    assert(LD32(header+0x754)==2);
    now+=70000000;quantity_pointer(&cpu,sa,0x4b);assert(LD32(header+0x754)==1);
    now+=70000000;quantity_pointer(&cpu,sa,0x4b);assert(LD32(header+0x754)==1);
    gesture_down=false;frame_release=true;quantity_pointer(&cpu,sa,0x4b);frame_release=false;
    // Buying uses a derived five-row list. It must update its own selection
    // just like the selling grid, without recentering or replaying hover.
    shop_screen=screen;ST64(screen,0x7001cfc958ull);ST64(quest_widget,0x7001cfcf78ull);
    ST32(quest_widget+0x30c,1);ST32(quest_widget+0x310,1);
    unsigned before_shop=quest_selections;
    assert(quest_focus(&cpu,screen,node)&&quest_selections==before_shop+1);
    for(unsigned i=0;i<120;i++)assert(quest_focus(&cpu,screen,node));
    assert(quest_selections==before_shop+1);
    assert(quest_focus(&cpu,screen,other)&&quest_selections==before_shop+2);
    assert(LD32(quest_widget+0x2dc)==0);
    shop_screen=0;ST64(screen,0x7001cf9ad8ull);ST64(quest_widget,0x7001cdbb58ull);
    // Native yaw changes must leave the actor translation and UI mode intact.
#ifdef _WIN32
    void *yaw_memory=VirtualAlloc((void*)0x7001e10000ull,65536,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
#else
    void *yaw_memory=mmap((void*)0x7001e10000ull,65536,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
#endif
    assert(yaw_memory==(void*)0x7001e10000ull);
    uint64_t owner=GUEST_LO+0xe000,actor=GUEST_LO+0xe400;
    ST64(0x7001e15fb8ull,owner);ST64(owner+0x48,actor);ST8(owner+0x1f4,0x20);
    float original[12]={1,0,0,12,0,1,0,34,0,0,1,56};
    memcpy((void*)(uintptr_t)(actor+0x398),original,sizeof original);
    *(float*)(uintptr_t)0x7001e15fa8ull=-32.5f;*(float*)(uintptr_t)0x7001e15facull=-2.5f;
    inventory_rotate(&cpu,100);
    assert(LD8(owner+0x1f4)==0x20&&!memcmp(original,(void*)(uintptr_t)(actor+0x398),sizeof original));
    assert(fabsf(*(float*)(uintptr_t)0x7001e15fa8ull-13.5f)<.001f);
    pc_cursor_frame();assert(!preview_defaults_saved);
    assert(*(float*)(uintptr_t)0x7001e15fa8ull==-32.5f&&*(float*)(uintptr_t)0x7001e15facull==-2.5f);
#ifdef _WIN32
    VirtualFree(yaw_memory,0,MEM_RELEASE);
#else
    munmap(yaw_memory,65536);
#endif
    // A controller can open the map before pointer mode is active. It must
    // keep the native map helpers in charge, with no stale mouse restoration.
    active=false;quantity_edit=false;pointer_gamepad_input=false;
    event.type=SDL_EVENT_GAMEPAD_BUTTON_DOWN;event.gbutton.button=SDL_GAMEPAD_BUTTON_START;
    assert(!pc_cursor_event(&event)&&pointer_gamepad_input);
    active=true;map_canvas_active=true;map_view_valid=map_sent_valid=true;
    map_down=map_anchor_active=map_picker_seen=true;click_pending=true;
    held=true;confirm_until=now+100000000;wheel=3;
    event.gbutton.button=SDL_GAMEPAD_BUTTON_SOUTH;
    assert(!pc_cursor_event(&event)&&!held&&!wheel&&!confirm_until);
    assert(!pc_cursor_map_navigation()&&rt_pc_map_focus(&cpu,0)==0);
    uint64_t map_screen=GUEST_LO+0xf000;
    ST32(g_site.pause_state,2);ST64(sa+8*0x2a,map_screen);ST64(sa+8*0x2f,0);
    ST64(map_screen,0x7001ce8298ull);ST8(map_screen+0xfe,2);
    ST32(map_screen+0x880,12345);special_frame=frame;
    assert(!native_special(&cpu,sa,0x7000123404));
    assert(LD32(map_screen+0x880)==12345&&!map_view_valid&&!map_canvas_active&&!map_down&&!map_anchor_active&&!click_pending);
    // No axis event at rest or within the configured dead zone steals focus.
    pointer_gamepad_input=pointer_keyboard_input=false;g_settings.stick_deadzone[0]=.25f;
    event.type=SDL_EVENT_GAMEPAD_AXIS_MOTION;event.gaxis.axis=SDL_GAMEPAD_AXIS_LEFTX;
    event.gaxis.value=2000;assert(!pc_cursor_event(&event)&&!pointer_gamepad_input);
    event.gaxis.value=10000;assert(!pc_cursor_event(&event)&&pointer_gamepad_input&&pointer_keyboard_input);
    map_view_valid=map_sent_valid=map_canvas_active=true;position_inside=false;
    pc_cursor_frame();assert(!map_view_valid&&!map_sent_valid&&!map_canvas_active);
    // Stationary/synthetic mouse motion is not a takeover; real movement is.
    event.type=SDL_EVENT_MOUSE_MOTION;event.motion.xrel=event.motion.yrel=0;
    assert(pc_cursor_event(&event)&&pointer_gamepad_input);
    event.motion.xrel=1;assert(pc_cursor_event(&event)&&!pointer_gamepad_input&&!pointer_keyboard_input);
    map_canvas_active=true;assert(pc_cursor_map_navigation()&&rt_pc_map_focus(&cpu,0)==1);
    // WASD's pointer-map navigation remains available after controller use.
    pointer_gamepad_input=true;event.type=SDL_EVENT_KEY_DOWN;event.key.scancode=SDL_SCANCODE_W;
    assert(!pc_cursor_event(&event)&&!pointer_gamepad_input&&pc_cursor_map_navigation());
    // A click acts on what was under the pointer as the button went down, though the hand had moved on by the time the
    // game's UI looked at the mouse (#1947). The next frame the pointer is where the hand is.
    map_canvas_active=false;active=focused=true;window_width=1280;window_height=720;
    frame++;sample_pointer();
    event.type=SDL_EVENT_MOUSE_BUTTON_DOWN;event.button.button=SDL_BUTTON_LEFT;event.button.x=360;event.button.y=360;
    assert(pc_cursor_event(&event));
    event.type=SDL_EVENT_MOUSE_MOTION;event.motion.x=458;event.motion.y=360;event.motion.xrel=98;
    assert(pc_cursor_event(&event));
    frame++;sample_pointer();assert(frame_press&&!click_pending);
    event.type=SDL_EVENT_MOUSE_BUTTON_UP;event.button.x=458;assert(pc_cursor_event(&event));
    frame++;sample_pointer();assert(click_pending&&point[0]==-280&&point[1]==0);
    click_pending=false;frame++;sample_pointer();assert(point[0]==-182);
    pc_cursor_reset();assert(!options_scroll_valid&&!options_screen_active&&!options_rows_active);
    assert(!pointer_gamepad_input);
    puts("PASS: controller opens/owns map, native helper bypass, cursor-cache release outside window, stick dead zone, mouse reclaim and WASD preservation");
    // Quick equipment: clicks cannot select, nor movement as the menu opens; wheel moves once and
    // clamps. The cursor is hidden even if its old absolute position is outside.
    quick_test_screen=GUEST_LO+0xa000;quick_test_list=GUEST_LO+0xe000;
    ST64(sa+8*0x2d,quick_test_screen);ST64(quick_test_screen,0x7001cf51d8ull);
    ST8(quick_test_screen+0xfe,2);ST32(g_site.pause_state,4);
    ST64(quick_test_screen+0x37a8,quick_test_list);ST32(quick_test_screen+0x3880,3);
    ST32(quick_test_list+0x2ac,3);
    for(int i=0;i<3;i++)ST32(quick_test_screen+0x3884+4*i,10+10*i);
    ST32(quick_test_screen+0x387c,20);focused=true;position_inside=false;
    pc_cursor_frame();assert(quick_wheel_only&&pc_cursor_hide_system());
    event.type=SDL_EVENT_MOUSE_MOTION;event.motion.xrel=400;event.motion.yrel=200;
    assert(pc_cursor_event(&event));
    event.type=SDL_EVENT_MOUSE_BUTTON_DOWN;event.button.button=SDL_BUTTON_LEFT;
    assert(pc_cursor_event(&event)&&!held);
    gesture_down=gesture_dragged=true;gesture_delta[0]=500;click_pending=true;
    frame++;assert(native_special(&cpu,sa,0));assert(!quick_test_moves&&!click_pending);
    event.type=SDL_EVENT_MOUSE_WHEEL;event.wheel.y=-1;
    assert(pc_cursor_event(&event));frame++;assert(native_special(&cpu,sa,0));
    assert(quick_test_moves==1&&LD32(quick_test_screen+0x387c)==30);
    assert(pc_cursor_event(&event));frame++;native_special(&cpu,sa,0);assert(quick_test_moves==1);
    event.wheel.y=1;assert(pc_cursor_event(&event));frame++;native_special(&cpu,sa,0);
    assert(quick_test_moves==2&&LD32(quick_test_screen+0x387c)==20);
    // A clear move to the side chooses (#1564): an item for 300 counts, half as many at sensitivity 2
    #define QUICK_MOVE(x,y,moves,item) do {event.type=SDL_EVENT_MOUSE_MOTION;event.motion.xrel=x;event.motion.yrel=y; \
        assert(pc_cursor_event(&event));frame++;assert(native_special(&cpu,sa,0)); \
        assert(quick_test_moves==moves&&LD32(quick_test_screen+0x387c)==item);} while(0)
    g_settings.mouse_sens=1;
    QUICK_MOVE(400,0,2,20);                         // just after the wheel: nothing
    now+=QUICK_REST_NS+1;ST32(quick_test_screen+0x387c,10);
    QUICK_MOVE(200,0,2,10);QUICK_MOVE(1000,20,3,20);QUICK_MOVE(1000,0,3,20);  // a flick: one item, then a short rest
    now+=QUICK_REPEAT_NS+1;QUICK_MOVE(310,0,4,30);
    now+=QUICK_REPEAT_NS+1;QUICK_MOVE(900,0,4,30);  // the end of the list holds, and the way back is not longer
    now+=QUICK_REPEAT_NS+1;QUICK_MOVE(-310,0,5,20);
    now+=QUICK_REST_NS+1;QUICK_MOVE(-200,0,5,20);now+=QUICK_REST_NS+1;QUICK_MOVE(-200,0,5,20);  // a pause between
    now+=QUICK_REST_NS+1;QUICK_MOVE(-100,350,5,20);QUICK_MOVE(-250,0,5,20);  // up and down
    now+=QUICK_REST_NS+1;g_settings.mouse_sens=2;QUICK_MOVE(160,0,6,30);now+=QUICK_REPEAT_NS+1;QUICK_MOVE(-160,0,7,20);g_settings.mouse_sens=0;
    event.type=SDL_EVENT_KEY_DOWN;event.key.scancode=SDL_SCANCODE_RIGHT;
    assert(!pc_cursor_event(&event));assert(pc_cursor_buttons(1ull<<14)==(1ull<<14));
    ST32(g_site.pause_state,0);ST64(sa+8*0x2d,0);pc_cursor_frame();assert(!quick_wheel_only);
    // Game Over has pause state zero and is neither title nor pause UI. Its
    // native cursor nodes must get hover/help and one confirm, without touching
    // loaded background screens or replaying stationary hover callbacks.
    pc_cursor_reset();test_menu_ui=false;ST8(header+0xfe,0);
    ST64(screen,0x7001cef0a8ull);ST8(screen+0xfe,2);ST8(screen+0xfc,1);
    ST64(sa+8*0x30,screen);ST32(sm+0x28,0x4b);
    ST64(screen+0x90,node+0x40);ST32(screen+0x9c,0x40);
    ST64(node+0x48,other+0x40);ST64(other+0x48,screen+0x88);
    uint64_t second_button=GUEST_LO+0x6000,second_pane=GUEST_LO+0x6200;
    ST64(node,nvt);ST64(node+0x18,button);ST64(node+0x20,screen);ST64(button+0x60,pane);
    ST64(other,nvt);ST64(other+0x18,second_button);ST64(other+0x20,screen);ST64(second_button+0x60,second_pane);
    for(int i=0;i<2;i++) {
        uint64_t p=i?second_pane:pane;
        *(float*)(p+0x7c)=0;*(float*)(p+0x8c)=i?-154:-96;
        *(float*)(p+0x50)=264;*(float*)(p+0x54)=54;
        *(float*)(p+0x70)=*(float*)(p+0x84)=1;
        *(float*)(p+0x74)=*(float*)(p+0x80)=0;
    }
    pc_cursor_frame();assert(game_over_screen==screen&&pc_cursor_active()&&!dialogue_active);
    position_inside=true;point[0]=0;point[1]=-96;motion_at=now;sampled_frame=frame;
    cpu.x[0]=manager;cpu.x[1]=0;ST64(control+0x48,0);
    unsigned old_activations=activations;
    rt_pc_cursor_manager(&cpu,0x7000f57da8,0x7000123404);
    assert(activated_node==node&&activations==old_activations+1);
    for(int i=0;i<60;i++)rt_pc_cursor_manager(&cpu,0x7000f57da8,0x7000123404);
    assert(activations==old_activations+1);
    point[1]=-154;click_pending=true;
    rt_pc_cursor_manager(&cpu,0x7000f57da8,0x7000123404);
    assert(activated_node==other&&LD32(manager+0x10)==1&&!click_pending);
    // The clicked item stays the selected one while the game opens its window, though the pointer has moved on (#1947)
    point[1]=-96;rt_pc_cursor_manager(&cpu,0x7000f57da8,0x7000123404);
    assert(activated_node==other);
    now+=300000000;motion_at=now;rt_pc_cursor_manager(&cpu,0x7000f57da8,0x7000123404);
    assert(activated_node==node);
    point[1]=-154;click_pending=true;rt_pc_cursor_manager(&cpu,0x7000f57da8,0x7000123404);
    assert(activated_node==other&&LD32(manager+0x10)==1&&!click_pending);
    // Quit opens a different screen over Game Over. Its nodes must own hover
    // and clicks; the underlying Continue/Quit controls must not steal focus.
    uint64_t modal=GUEST_LO+0xa000,modal_node=GUEST_LO+0xe000,modal_button=GUEST_LO+0xe200,modal_pane=GUEST_LO+0xe400;
    ST64(sa+8*0x39,modal);ST64(modal,0x7001cfffe0ull);ST8(modal+0xfe,2);ST8(modal+0xfc,1);ST64(modal+0x28,ui);
    ST32(modal+0x9c,0x40);ST64(modal+0x90,modal_node+0x40);ST64(modal_node+0x48,modal+0x88);
    ST64(modal_node,nvt);ST64(modal_node+0x18,modal_button);ST64(modal_node+0x20,modal);ST64(modal_button+0x60,modal_pane);
    memcpy((void*)(uintptr_t)modal_pane,(void*)(uintptr_t)second_pane,0x100);
    *(float*)(modal_pane+0x8c)=-154;pc_cursor_frame();assert(game_over_screen==modal);
    click_pending=true;rt_pc_cursor_manager(&cpu,0x7000f57da8,0x7000123404);
    assert(activated_node==modal_node&&LD32(manager+0x10)==1&&!click_pending);
    ST64(sa+8*0x39,0);pc_cursor_frame();assert(game_over_screen==screen);
    rt_pc_cursor_manager(&cpu,0x7000f57da8,0x7000123404);assert(activated_node==other);
    g_settings.pc_cursor=false;pc_cursor_frame();assert(!pc_cursor_active());
    g_settings.pc_cursor=true;ST64(sa+8*0x30,0);pc_cursor_frame();assert(!game_over_screen&&!pc_cursor_active());
    // Savage Wind's quit question over Options is the same window, with Options still shown under it and its input
    // off. The question's buttons take the click; Options must not swallow it (#360).
    ST64(sa+8*0x39,modal);ST64(sa+8*0x34,screen);point[1]=-154;
    pc_cursor_frame();assert(!game_over_screen);
    quit_dialog=1;pc_cursor_frame();assert(game_over_screen==modal&&pc_cursor_active());
    ST32(manager+0x10,0);click_pending=true;rt_pc_cursor_manager(&cpu,0x7000f57da8,0x7000123404);
    assert(activated_node==modal_node&&LD32(manager+0x10)==1&&!click_pending);
    quit_dialog=0;ST64(sa+8*0x39,0);ST64(sa+8*0x34,0);pc_cursor_frame();assert(!game_over_screen);
    // MessageGet has no registered buttons and can open without a pause menu.
    // Recognition is by type, not index, and never steals ordinary attack clicks.
    for(unsigned i=0;i<0x4b;i++)ST64(sa+8*i,0);
    ST32(sm+0x28,0x4b);ST32(g_site.pause_state,0);test_menu_ui=false;
    ST64(sa+8*0x0b,header);ST64(header,0x7001cf5e78ull);ST8(header+0xfe,2);
    focused=true;pc_cursor_frame();assert(item_message_active&&pc_cursor_active());
    event.type=SDL_EVENT_MOUSE_BUTTON_DOWN;event.button.button=SDL_BUTTON_LEFT;
    assert(pc_cursor_event(&event)&&(pc_cursor_buttons(0)&1));
    event.type=SDL_EVENT_MOUSE_BUTTON_UP;assert(pc_cursor_event(&event));
    now+=60000000;assert(pc_cursor_buttons(0)==0);
    event.type=SDL_EVENT_MOUSE_BUTTON_DOWN;assert(pc_cursor_event(&event));
    ST8(header+0xfe,0);pc_cursor_frame();assert(!item_message_active&&pc_cursor_buttons(0)==0);
    ST8(header+0xfe,2);g_settings.pc_cursor=false;pc_cursor_frame();
    assert(!pc_cursor_event(&event)&&pc_cursor_buttons(0)==0);
    g_settings.pc_cursor=true;pc_cursor_frame();assert(pc_cursor_event(&event));
    event.type=SDL_EVENT_WINDOW_FOCUS_LOST;pc_cursor_event(&event);assert(pc_cursor_buttons(0)==0);
    focused=true;pc_cursor_frame();event.type=SDL_EVENT_MOUSE_BUTTON_DOWN;assert(pc_cursor_event(&event));
    pc_cursor_reset();assert(!item_message_active&&!item_confirm_until&&pc_cursor_buttons(0)==0);
    // Selling category wheel skips disabled/empty columns, clamps both ends,
    // and does not depend on the number of item pages within a category.
    uint64_t saved_master=quest_master;
    quest_master=quest_widget;
    uint64_t shop_columns=GUEST_LO+0xb000;
    for(unsigned i=0;i<7;i++) {
        uint64_t column=GUEST_LO+0xb100+0x400*i;
        ST64(shop_columns+8*i,column);
        ST32(column+0x29c,i>=3&&i<=5?4:0);
        ST8(column+0x38c,0);ST8(column+0x38d,0);
    }
    ST32(quest_widget+0x2e8,5);
    unsigned category_before=quest_categories_clicked;
    shop_category_scroll(&cpu,quest_widget,shop_columns,7,1);
    assert(quest_categories_clicked==category_before+1&&last_category==4);
    ST32(quest_widget+0x2e8,3);
    shop_category_scroll(&cpu,quest_widget,shop_columns,7,1);
    assert(quest_categories_clicked==category_before+1);
    shop_category_scroll(&cpu,quest_widget,shop_columns,7,-1);
    assert(quest_categories_clicked==category_before+2&&last_category==4);
    ST8(LD64(shop_columns+8*4)+0x38c,1);
    shop_category_scroll(&cpu,quest_widget,shop_columns,7,-1);
    assert(quest_categories_clicked==category_before+3&&last_category==5);
    ST32(quest_widget+0x2e8,5);
    shop_category_scroll(&cpu,quest_widget,shop_columns,7,-1);
    assert(quest_categories_clicked==category_before+3);
    // Actual selling layout: food is global page 8, not local page 0.
    for(unsigned i=0;i<7;i++)ST32(LD64(shop_columns+8*i)+0x2f4,i==4?4:1);
    ST8(LD64(shop_columns+8*4)+0x38c,0);
    shop_scroll_test_list=quest_widget;shop_test_pages=0;
    ST32(quest_widget+0x2e8,5);ST32(quest_widget+0x2dc,8);
    shop_page_scroll(&cpu,quest_widget,shop_columns,7,1);
    assert(last_category==4&&shop_test_pages==0);
    ST32(quest_widget+0x2e8,4);ST32(quest_widget+0x2dc,7);
    shop_page_scroll(&cpu,quest_widget,shop_columns,7,1);
    assert(shop_test_pages==1&&last_shop_page==6);
    shop_page_scroll(&cpu,quest_widget,shop_columns,7,-1);
    assert(last_category==5&&shop_test_pages==1);
    ST32(quest_widget+0x2dc,4);
    shop_page_scroll(&cpu,quest_widget,shop_columns,7,1);
    assert(last_category==3&&shop_test_pages==1);
    shop_scroll_test_list=0;
    quest_master=saved_master;
    // DLC pages own input while the title remains underneath. Wheel is
    // consumed once, stays within the native page count, and yields to keys.
    pc_cursor_reset();ST64(sa+8*0x3f,screen);ST64(screen,0x7001ced520ull);
    ST8(screen+0xfe,2);ST16(screen+0x2aa,0x40);ST32(screen+0x38c0,1);
    dlc_test_list=GUEST_LO+0xb000;ST64(screen+0x3628,dlc_test_list);
    ST64(dlc_test_list,0x7001cdbb58ull);ST32(dlc_test_list+0x2ac,10);
    ST32(dlc_test_list+0x2dc,0);ST64(screen+0x30,0);
    pc_cursor_frame();assert(dlc_screen==screen&&pc_cursor_active());
    position_inside=true;pointer_keyboard_input=false;wheel=-1;frame++;
    dlc_pointer(&cpu);assert(dlc_pages==1&&LD32(dlc_test_list+0x2dc)==1);
    dlc_pointer(&cpu);assert(dlc_pages==1);
    wheel=-100;frame++;dlc_pointer(&cpu);assert(LD32(dlc_test_list+0x2dc)==9);
    wheel=100;frame++;dlc_pointer(&cpu);assert(LD32(dlc_test_list+0x2dc)==0);
    pointer_keyboard_input=true;wheel=-1;frame++;dlc_pointer(&cpu);assert(LD32(dlc_test_list+0x2dc)==0);
    pointer_keyboard_input=false;wheel=0;gesture_down=gesture_dragged=true;
    gesture_delta[1]=81;frame++;dlc_pointer(&cpu);assert(LD32(dlc_test_list+0x2dc)==1);
    ST32(screen+0x38c0,2);wheel=-1;frame++;dlc_pointer(&cpu);assert(LD32(dlc_test_list+0x2dc)==1);
    // Hit the game's own arrow and footer layouts, using their measured
    // layout coordinates. Credits is deferred to the screen's normal tick.
    ST32(screen+0x38c0,1);wheel=0;gesture_down=gesture_dragged=false;
    uint64_t dl=GUEST_LO+0xe200,dp=GUEST_LO+0xe400;
    ST64(screen+0x30,dl);ST64(dl+0x18,dp);ST64(dp+0x28,dp+0x20);
    strcpy((char*)(uintptr_t)(dp+0xb8),"Pa_ArrowD_00");
    *(float*)(dp+0x70)=*(float*)(dp+0x84)=1;
    *(float*)(dp+0x74)=*(float*)(dp+0x80)=0;
    *(float*)(dp+0x7c)=166;*(float*)(dp+0x8c)=-187.2f;
    *(float*)(dp+0x50)=36;*(float*)(dp+0x54)=64;
    point[0]=166;point[1]=-187.2f;click_pending=true;frame++;
    dlc_pointer(&cpu);assert(LD32(dlc_test_list+0x2dc)==2&&!click_pending);
    strcpy((char*)(uintptr_t)(dp+0xb8),"Pa_GuideY_00");
    *(float*)(dp+0x7c)=559;*(float*)(dp+0x8c)=-285;
    *(float*)(dp+0x50)=440;*(float*)(dp+0x54)=40;
    point[0]=550;point[1]=-285;click_pending=true;frame++;
    dlc_pointer(&cpu);assert(LD8(screen+0x38c4)==1&&!click_pending);
    strcpy((char*)(uintptr_t)(dp+0xb8),"Pa_GuideB_00");
    *(float*)(dp+0x8c)=-318;point[1]=-318;click_pending=true;frame++;
    dlc_pointer(&cpu);assert((pc_cursor_buttons(0)&2)&&!click_pending);
    dlc_back_until=now+100;assert(pc_cursor_buttons(0)&2);
    pc_cursor_reset();assert(!dlc_screen&&!dlc_back_until&&dlc_frame==UINT64_MAX);
    // Adventure Log scrolls its visible mission viewport. The registry
    // contains both its category strip and a hidden list for another tab.
    uint64_t qm=GUEST_LO+0x4000,category_list=GUEST_LO+0x5000;
    uint64_t qr=GUEST_LO+0xd000,qhidden=GUEST_LO+0xa000,qcols=GUEST_LO+0xc000,qcol=GUEST_LO+0xc200;
    wheel_quest_list=GUEST_LO+0xb000;
    ST64(screen,0x7001cf9ad8ull);ST8(screen+0xfe,2);ST32(screen+0x3a48,2);
    ST32(screen+0x388,3);ST64(screen+0x390,qr);ST64(screen+0x3bb0,qm);ST64(qm+0x300,category_list);
    ST64(qr,category_list);ST64(qr+8,qhidden);ST64(qr+16,wheel_quest_list);
    ST64(category_list,0x7001cdbb58ull);ST32(category_list+0x2e8,2);
    ST64(qhidden,0x7001cdbb58ull);ST8(qhidden+0x2c,0);
    ST64(wheel_quest_list,0x7001cdbb58ull);ST8(wheel_quest_list+0x2c,1);
    ST32(wheel_quest_list+0xc0,1);ST32(wheel_quest_list+0x2e8,2);
    ST32(wheel_quest_list+0x288,4);ST64(wheel_quest_list+0x290,qcols);ST64(qcols+16,qcol);ST32(qcol+0x29c,14);
    uint64_t qview=GUEST_LO+0xe800;ST64(qcol+0x10,qview);
    *(float*)(qview+0x34)=126;*(float*)(qview+0x44)=70;
    // Child row caches can retain the previous category's displaced origin.
    // The master viewport remains at the actual visible panel position.
    *(float*)(category_list+0x304)=-260;*(float*)(category_list+0x308)=-30;
    *(float*)(wheel_quest_list+0x304)=-1960;*(float*)(wheel_quest_list+0x308)=-380;
    *(float*)(qcol+0x2f8)=-243;*(float*)(qcol+0x300)=243;
    *(float*)(qcol+0x2fc)=-203;*(float*)(qcol+0x304)=203;
    *(float*)(wheel_quest_list+0x2b4)=0;*(float*)(wheel_quest_list+0x2bc)=3000;
    *(float*)(wheel_quest_list+0x2c4)=1134;*(float*)(wheel_quest_list+0x2d4)=1134;ST32(wheel_quest_list+0x30c,6);ST32(wheel_quest_list+0x310,6);
    point[0]=-260;point[1]=0;wheel=-1;frame++;cpu.x[0]=manager;
    assert(quest_scroll(&cpu,screen)&&quest_view_scrolls==1&&cpu.x[0]==manager);
    assert(*(float*)(wheel_quest_list+0x2c4)==1134);
    assert(*(float*)(wheel_quest_list+0x2d4)==1204&&LD32(wheel_quest_list+0x30c)==6&&LD32(wheel_quest_list+0x310)==6);
    assert(quest_scroll(&cpu,screen)&&quest_view_scrolls==1);
    wheel=-100;frame++;assert(quest_scroll(&cpu,screen));assert(*(float*)(wheel_quest_list+0x2d4)==1414);
    wheel=100;frame++;assert(quest_scroll(&cpu,screen));assert(*(float*)(wheel_quest_list+0x2d4)==784);
    // Fourteen rows at 70px pitch with 126px cells occupy 1036px;
    // a 406px viewport ends 630px after the native category origin.
    wheel=-100;frame++;assert(quest_scroll(&cpu,screen));
    unsigned end_calls=quest_view_scrolls;wheel=-100;frame++;
    assert(quest_scroll(&cpu,screen)&&quest_view_scrolls==end_calls);
    ST32(qcol+0x29c,3);wheel=-1;frame++;assert(quest_scroll(&cpu,screen));
    assert(*(float*)(wheel_quest_list+0x2d4)==784); // short lists cannot scroll
    ST32(qcol+0x29c,14);*(float*)(wheel_quest_list+0x2b4)=900;
    wheel=-100;frame++;assert(quest_scroll(&cpu,screen));assert(*(float*)(wheel_quest_list+0x2d4)==1530);
    wheel=100;frame++;assert(quest_scroll(&cpu,screen));assert(*(float*)(wheel_quest_list+0x2d4)==900);
    // Memories starts after three reserved category slots, not at zero.
    *(float*)(wheel_quest_list+0x2b4)=0;quest_test_origin=1176;
    ST32(category_list+0x2e8,3);ST32(wheel_quest_list+0x2e8,3);ST64(qcols+24,qcol);ST32(qcol+0x29c,18);
    wheel=-100;frame++;assert(quest_scroll(&cpu,screen));assert(*(float*)(wheel_quest_list+0x2d4)==2086);
    wheel=100;frame++;assert(quest_scroll(&cpu,screen));assert(*(float*)(wheel_quest_list+0x2d4)==1176);
    point[0]=300;wheel=-1;frame++;assert(!quest_scroll(&cpu,screen)&&wheel==-1);
    point[0]=-260;pointer_keyboard_input=true;frame++;assert(!quest_scroll(&cpu,screen));
    // The loaded Adventure Log is page 2; page 1 is an intermediate state.
    pointer_keyboard_input=false;ST32(screen+0x3a48,1);frame++;assert(!quest_scroll(&cpu,screen));
    ST32(screen+0x3a48,0);frame++;assert(!quest_scroll(&cpu,screen));
    pc_cursor_reset();assert(quest_scroll_frame==UINT64_MAX);
    // Only pointer-owned map navigation borrows D-pad Left for native Y.
    pc_cursor_reset();active=focused=true;g_settings.pc_cursor=true;map_canvas_active=true;
    assert(pc_cursor_sensor_active());
    assert(pc_cursor_buttons((1ull<<12)|(1ull<<5))==(8|(1ull<<5)));
    assert(pc_cursor_buttons(1ull<<5)==(1ull<<5));
    // The interactive map's strip up over it: closed, D-pad Left is still the sensor's; open, it isn't; the map gone, it is
    StripView strip={-168,-251,42,{-590,-335,-490,-305},true,false};
    map_strip_frame(&strip);assert(pc_cursor_buttons(1ull<<12)==8);
    map_strip_act(STRIP_OPEN);assert(!pc_cursor_sensor_active()&&pc_cursor_map_navigation()&&pc_cursor_buttons(1ull<<12)==1ull<<12);
    now+=200000000;assert(pc_cursor_buttons(1ull<<12)==8);
    // A click on an icon is the strip's alone; one on the map beside it, and its release over the strip, the map's
    map_strip_frame(&strip);
    {
        window_width=1280;window_height=720;
        SDL_Event click={0};click.button.button=SDL_BUTTON_LEFT;click.button.x=640;click.button.y=360+251;
        unsigned p=presses,r=releases;
        click.type=SDL_EVENT_MOUSE_BUTTON_DOWN;assert(pc_cursor_event(&click)&&presses==p&&!held);
        click.type=SDL_EVENT_MOUSE_BUTTON_UP;assert(pc_cursor_event(&click)&&releases==r&&map_strip_switched()==1u<<4);
        click.button.y=360;click.type=SDL_EVENT_MOUSE_BUTTON_DOWN;assert(pc_cursor_event(&click)&&presses==p+1&&held);
        click.button.y=360+251;click.type=SDL_EVENT_MOUSE_BUTTON_UP;assert(pc_cursor_event(&click)&&releases==r+1&&!held&&!map_strip_switched());
    }
    now+=200000000;
    pointer_gamepad_input=true;assert(!pc_cursor_sensor_active());
    assert(pc_cursor_buttons(1ull<<12)==(1ull<<12));
    pointer_gamepad_input=false;map_canvas_active=false;
    assert(pc_cursor_buttons(1ull<<12)==(1ull<<12));
    map_canvas_active=true;g_settings.pc_cursor=false;
    assert(pc_cursor_buttons(1ull<<12)==(1ull<<12));g_settings.pc_cursor=true;
    // The slate's Album and Compendium (#1864): a wheel notch is one flick of the right stick, down to the next page
    {
        uint64_t mgr=(uint64_t)(uintptr_t)memory+0xb000,list=mgr+0x100,page=mgr+0x400,box=mgr+0x600,state=mgr+0x800;
        memset((void*)(uintptr_t)mgr,0,0x900);
        uint64_t old_mgr=g_site.screen_mgr,old_pause=g_site.pause_state;
        g_site.screen_mgr=mgr+0x80;ST64(mgr+0x80,mgr);g_site.pause_state=state;ST32(state,2);
        ST32(mgr+0x28,0x55);ST64(mgr+0x30,list);
        ST64(list+8*0x3e,box);
        ST8(page+0xfe,2);map_canvas_active=false;
        const uint64_t pages[]={0x7001ce67b0ull,0x7001ce9080ull};
        for(unsigned i=0;i<2;i++) {
            ST64(page,pages[i]);ST64(list+8*0x20,i?0:page);ST64(list+8*0x21,i?page:0);now+=1000000000;wheel=0;assert(!pc_cursor_page_stick());
            wheel=-1;assert(pc_cursor_page_stick()==1&&!wheel);
            now+=79000000;assert(pc_cursor_page_stick()==1);
            now+=1000000;assert(!pc_cursor_page_stick());now+=1000000000;assert(!pc_cursor_page_stick());
            wheel=1;assert(pc_cursor_page_stick()==-1);now+=1000000000;assert(!pc_cursor_page_stick());
            // Three notches are three flicks with the stick at rest between them; a long spin ends soon after
            unsigned flicks=0;int last=0;
            wheel=-3;for(int t=0;t<300;t++){int v=pc_cursor_page_stick();assert(v>=0);flicks+=v&&!last;last=v;now+=10000000;}
            assert(flicks==3&&!wheel);
            wheel=-40;flicks=0;for(int t=0;t<300;t++){int v=pc_cursor_page_stick();flicks+=v&&!last;last=v;now+=10000000;}
            assert(flicks==4&&!wheel);
        }
        // Off, or the controller's turn: untouched. A question over the page, or the Runes: the notches are dropped
        g_settings.pc_cursor=false;wheel=-1;assert(!pc_cursor_page_stick()&&wheel==-1);g_settings.pc_cursor=true;
        ST8(box+0xfe,2);assert(!pc_cursor_page_stick()&&!wheel);ST8(box+0xfe,0);
        ST64(list+8*0x21,0);ST64(list+8*0x1f,page);ST64(page,0x7001cea188ull);wheel=-1;assert(!pc_cursor_page_stick()&&!wheel);
        // Any other screen keeps its own wheel: the map (the page hidden), the inventory, play
        ST64(list+8*0x1f,0);ST64(list+8*0x20,page);ST64(page,pages[0]);ST8(page+0xfe,0);wheel=-1;assert(!pc_cursor_page_stick()&&wheel==-1);
        ST8(page+0xfe,2);ST32(state,4);assert(!pc_cursor_page_stick()&&wheel==-1);
        ST32(state,0);assert(!pc_cursor_page_stick()&&wheel==-1);
        wheel=0;g_site.screen_mgr=old_mgr;g_site.pause_state=old_pause;map_canvas_active=true;
        memset((void*)(uintptr_t)mgr,0,0x900);
    }
    // The panel's visibility survives a trip to the compendium; a one-tick
    // open request cannot tell us who should receive input on return.
    sensor_test_screen=(uint64_t)(uintptr_t)memory+0xb000;
    sensor_test_panel=(uint64_t)(uintptr_t)memory+0xc000;
    memset((void*)(uintptr_t)sensor_test_panel,0,0x200);
    strcpy((char*)(uintptr_t)(sensor_test_panel+0xb8),"N_All_00");
    ST8(sensor_test_panel+0x58,1);ST8(sensor_test_panel+0x5a,255);
    assert(map_sensor_panel(&cpu,sensor_test_screen));
    ST8(sensor_test_panel+0x5a,0);assert(!map_sensor_panel(&cpu,sensor_test_screen));
    ST8(sensor_test_panel+0x5a,255);assert(map_sensor_panel(&cpu,sensor_test_screen));
    ST8(sensor_test_panel+0x58,0);assert(!map_sensor_panel(&cpu,sensor_test_screen));
    sensor_test_screen=sensor_test_panel=0;pc_cursor_reset();assert(!pc_cursor_sensor_active());
    puts("PASS: DLC navigation and Adventure Log scrolling; Options scroll/click/shared focus, SDL ownership/cursor visibility, page rebuild, Adventure Log/Ability Controls list registry, stationary hover, nested category clicks/locks, viewport preservation, pause header transitions/modal priority, quit question over Options, setting gate and reboot reset, durability numbers on the sliding tiles (synthetic host state).");
#ifdef _WIN32
    VirtualFree(vt_memory,0,MEM_RELEASE);
    VirtualFree(memory,0,MEM_RELEASE);
#else
    munmap(vt_memory,65536);
    munmap(memory,65536);
#endif
    return 0;
}
