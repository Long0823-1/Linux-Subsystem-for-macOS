#include "lsm/compositor.hpp"
#include "lsm/window_viewport.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <thread>
#include <poll.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <clocale>
#include <fstream>
#include <sstream>
#include <vector>
// Minimal dynamically-loaded Xlib surface. This keeps the Arch build free of X11
// development headers while using the real Xwayland/X11 server at runtime.
namespace {
using Display=void; using Window=unsigned long; using GC=void*; using Visual=void; using Atom=unsigned long; using KeySym=unsigned long;
struct XImage{
 int width,height,xoffset,format; char* data; int byte_order,bitmap_unit,bitmap_bit_order,bitmap_pad,depth,bytes_per_line,bits_per_pixel;
 unsigned long red_mask,green_mask,blue_mask; void* obdata;
 struct Funcs{void* create_image;void* destroy_image;void* get_pixel;void* put_pixel;void* sub_image;void* add_pixel;} f;
};
struct XAnyEvent{int type;unsigned long serial;int send_event;Display* display;Window window;};
struct XKeyEvent{int type;unsigned long serial;int send_event;Display* display;Window window,root,subwindow;unsigned long time;int x,y,x_root,y_root;unsigned int state,keycode;int same_screen;};
struct XButtonEvent{int type;unsigned long serial;int send_event;Display* display;Window window,root,subwindow;unsigned long time;int x,y,x_root,y_root;unsigned int state,button;int same_screen;};
struct XMotionEvent{int type;unsigned long serial;int send_event;Display* display;Window window,root,subwindow;unsigned long time;int x,y,x_root,y_root;unsigned int state;char is_hint;int same_screen;};
struct XConfigureEvent{int type;unsigned long serial;int send_event;Display* display;Window event,window;int x,y,width,height,border_width;Window above;int override_redirect;};
struct XClientMessageEvent{int type;unsigned long serial;int send_event;Display* display;Window window;Atom message_type;int format;union{char b[20];short s[10];long l[5];} data;};
struct XFocusChangeEvent{int type;unsigned long serial;int send_event;Display* display;Window window;int mode,detail;};
union XEvent{int type;XAnyEvent xany;XKeyEvent xkey;XButtonEvent xbutton;XMotionEvent xmotion;XConfigureEvent xconfigure;XClientMessageEvent xclient;XFocusChangeEvent xfocus;long pad[24];};
constexpr long KeyPressMask=1L<<0,KeyReleaseMask=1L<<1,ButtonPressMask=1L<<2,ButtonReleaseMask=1L<<3,PointerMotionMask=1L<<6,ExposureMask=1L<<15,StructureNotifyMask=1L<<17,FocusChangeMask=1L<<21,PropertyChangeMask=1L<<22;
constexpr int KeyPress=2,KeyRelease=3,ButtonPress=4,ButtonRelease=5,MotionNotify=6,FocusIn=9,FocusOut=10,Expose=12,MapNotify=19,ConfigureNotify=22,PropertyNotify=28,ClientMessage=33;
constexpr int ZPixmap=2;
struct XApi{
 void* lib=nullptr;
 Display* (*open_display)(const char*)=nullptr; int (*close_display)(Display*)=nullptr;
 int (*default_screen)(Display*)=nullptr; Window (*root_window)(Display*,int)=nullptr;
 int (*default_depth)(Display*,int)=nullptr; Visual* (*default_visual)(Display*,int)=nullptr;
 Window (*create_simple_window)(Display*,Window,int,int,unsigned,unsigned,unsigned,unsigned long,unsigned long)=nullptr;
 int (*select_input)(Display*,Window,long)=nullptr; int (*map_window)(Display*,Window)=nullptr;
 int (*unmap_window)(Display*,Window)=nullptr;
 int (*destroy_window)(Display*,Window)=nullptr; int (*store_name)(Display*,Window,const char*)=nullptr;
 int (*move_resize_window)(Display*,Window,int,int,unsigned,unsigned)=nullptr;
 int (*move_window)(Display*,Window,int,int)=nullptr;
 int (*raise_window)(Display*,Window)=nullptr;
 int (*iconify_window)(Display*,Window,int)=nullptr;
 GC (*create_gc)(Display*,Window,unsigned long,void*)=nullptr; int (*free_gc)(Display*,GC)=nullptr;
 XImage* (*create_image)(Display*,Visual*,unsigned,int,int,char*,unsigned,unsigned,int,int)=nullptr;
 int (*put_image)(Display*,Window,GC,XImage*,int,int,int,int,unsigned,unsigned)=nullptr;
 int (*destroy_image)(XImage*)=nullptr; int (*flush)(Display*)=nullptr; int (*pending)(Display*)=nullptr;
 int (*next_event)(Display*,XEvent*)=nullptr; Atom (*intern_atom)(Display*,const char*,int)=nullptr;
 int (*set_wm_protocols)(Display*,Window,Atom*,int)=nullptr; KeySym (*lookup_keysym)(XKeyEvent*,int)=nullptr;
 int (*connection_number)(Display*)=nullptr;
 int (*send_event)(Display*,Window,int,long,XEvent*)=nullptr;
 int (*change_property)(Display*,Window,Atom,Atom,int,int,const unsigned char*,int)=nullptr;
 int (*get_window_property)(Display*,Window,Atom,long,long,int,Atom,Atom*,int*,unsigned long*,unsigned long*,unsigned char**)=nullptr;
 int (*free_mem)(void*)=nullptr;
 char* (*get_default)(Display*,const char*,const char*)=nullptr;
 // ARGB (depth 32) visual for rounded corners/transparency; optional.
 int (*match_visual_info)(Display*,int,int,int,void*)=nullptr;
 Window (*create_window)(Display*,Window,int,int,unsigned,unsigned,unsigned,int,unsigned,Visual*,unsigned long,void*)=nullptr;
 unsigned long (*create_colormap)(Display*,Window,Visual*,int)=nullptr;
 // XIM (host IME on X11): all optional, absence = plain key path.
 void* (*open_im)(Display*,void*,const char*,const char*)=nullptr;
 int (*close_im)(void*)=nullptr;
 void* (*create_ic)(void*,...)=nullptr;
 void (*destroy_ic)(void*)=nullptr;
 void (*set_ic_focus)(void*)=nullptr;
 void (*unset_ic_focus)(void*)=nullptr;
 int (*filter_event)(XEvent*,Window)=nullptr;
 int (*utf8_lookup_string)(void*,XKeyEvent*,char*,int,KeySym*,int*)=nullptr;
 char* (*set_locale_modifiers)(const char*)=nullptr;
 int (*supports_locale)()=nullptr;
 template<typename T> bool sym(T& fn,const char* n){fn=reinterpret_cast<T>(dlsym(lib,n));return fn!=nullptr;}
 bool load(std::string& err){
   lib=dlopen("libX11.so.6",RTLD_NOW|RTLD_LOCAL); if(!lib){err=dlerror()?dlerror():"libX11.so.6 not found";return false;}
   bool ok=sym(open_display,"XOpenDisplay")&&sym(close_display,"XCloseDisplay")&&sym(default_screen,"XDefaultScreen")
     &&sym(root_window,"XRootWindow")&&sym(default_depth,"XDefaultDepth")&&sym(default_visual,"XDefaultVisual")
     &&sym(create_simple_window,"XCreateSimpleWindow")&&sym(select_input,"XSelectInput")&&sym(map_window,"XMapWindow")&&sym(unmap_window,"XUnmapWindow")
     &&sym(destroy_window,"XDestroyWindow")&&sym(store_name,"XStoreName")&&sym(move_resize_window,"XMoveResizeWindow")&&sym(move_window,"XMoveWindow")
     &&sym(create_gc,"XCreateGC")&&sym(free_gc,"XFreeGC")&&sym(create_image,"XCreateImage")&&sym(put_image,"XPutImage")
     &&sym(destroy_image,"XDestroyImage")&&sym(flush,"XFlush")&&sym(pending,"XPending")&&sym(next_event,"XNextEvent")
     &&sym(intern_atom,"XInternAtom")&&sym(set_wm_protocols,"XSetWMProtocols")&&sym(lookup_keysym,"XLookupKeysym")
     &&sym(connection_number,"XConnectionNumber")&&sym(change_property,"XChangeProperty");
   sym(get_window_property,"XGetWindowProperty");sym(free_mem,"XFree");sym(raise_window,"XRaiseWindow");sym(iconify_window,"XIconifyWindow");
   sym(get_default,"XGetDefault");  // optional: Xft.dpi scale detection
   sym(send_event,"XSendEvent");
   sym(match_visual_info,"XMatchVisualInfo");sym(create_window,"XCreateWindow");
   sym(create_colormap,"XCreateColormap");
   sym(open_im,"XOpenIM");sym(close_im,"XCloseIM");sym(create_ic,"XCreateIC");
   sym(destroy_ic,"XDestroyIC");sym(set_ic_focus,"XSetICFocus");
   sym(unset_ic_focus,"XUnsetICFocus");sym(filter_event,"XFilterEvent");
   sym(utf8_lookup_string,"Xutf8LookupString");
   sym(set_locale_modifiers,"XSetLocaleModifiers");sym(supports_locale,"XSupportsLocale");
   if(!ok)err="libX11 missing required symbols"; return ok;
 }
};
struct XRRMonitorInfo{Atom name;int primary,automatic,noutput,x,y,width,height,mwidth,mheight;Window* outputs;};
struct XRandRApi{
 void* lib=nullptr;
 XRRMonitorInfo* (*get_monitors)(Display*,Window,int,int*)=nullptr;
 void (*free_monitors)(XRRMonitorInfo*)=nullptr;
 bool load(){
   lib=dlopen("libXrandr.so.2",RTLD_NOW|RTLD_LOCAL); if(!lib)return false;
   get_monitors=reinterpret_cast<decltype(get_monitors)>(dlsym(lib,"XRRGetMonitors"));
   free_monitors=reinterpret_cast<decltype(free_monitors)>(dlsym(lib,"XRRFreeMonitors"));
   return get_monitors&&free_monitors;
 }
};
uint32_t keysym_to_vk(KeySym ks){
 if(ks>='a'&&ks<='z')return static_cast<uint32_t>(ks-'a'+'A');
 if(ks>='A'&&ks<='Z')return static_cast<uint32_t>(ks);
 if(ks>='0'&&ks<='9')return static_cast<uint32_t>(ks);
 switch(ks){
  case 0xff0d:return 0x0d;case 0xff09:return 0x09;case 0x0020:return 0x20;case 0xff08:return 0x08;case 0xff1b:return 0x1b;
  case 0xffeb:case 0xffec:return 0x5b;case 0xffe1:return 0xa0;case 0xffe2:return 0xa1;case 0xffe9:case 0xffea:return 0xa4;
  case 0xffe3:return 0xa2;case 0xffe4:return 0xa3;case 0xff51:return 0x25;case 0xff53:return 0x27;case 0xff54:return 0x28;case 0xff52:return 0x26;
  case 0xffff:return 0x2e;
  // Punctuation (unshifted and shifted keysyms share the physical
  // key): minus is ー in Japanese input and was dropped before.
  case 0x2d:case 0x5f:return 0xbd;case 0x3d:case 0x2b:return 0xbb;
  case 0x5b:case 0x7b:return 0xdb;case 0x5d:case 0x7d:return 0xdd;
  case 0x3b:case 0x3a:return 0xba;case 0x27:case 0x22:return 0xde;
  case 0x60:case 0x7e:return 0xc0;case 0x5c:case 0x7c:return 0xdc;
  case 0x2c:case 0x3c:return 0xbc;case 0x2e:case 0x3e:return 0xbe;
  case 0x2f:case 0x3f:return 0xbf;
  case 0xffe5:return 0x14; // caps lock
  case 0xff50:return 0x24;case 0xff57:return 0x23;
  case 0xff55:return 0x21;case 0xff56:return 0x22;
  case 0xffbe:return 0x70;case 0xffbf:return 0x71;case 0xffc0:return 0x72;
  case 0xffc1:return 0x73;case 0xffc2:return 0x74;case 0xffc3:return 0x75;
  case 0xffc4:return 0x76;case 0xffc5:return 0x77;case 0xffc6:return 0x78;
  case 0xffc7:return 0x79;case 0xffc8:return 0x7a;case 0xffc9:return 0x7b;
  case 0xff2a:case 0xff22:case 0xff30:return 0xf0; // zenkaku-hankaku/muhenkan/eisu
  case 0xff21:case 0xff23:case 0xff27:case 0xff31:return 0xf1; // kanji/henkan/hiragana-katakana/kana
  default:return 0;
 }
}
uint32_t mods(unsigned state){uint32_t m=0;if(state&1)m|=1;if(state&4)m|=2;if(state&8)m|=4;if(state&64)m|=8;return m;}
// ---- Native Wayland rootless backend (xdg-shell, wl_shm, wl_seat) ----
// Dynamically loaded libwayland-client, like the X11 path loads libX11, so
// the build needs no Wayland development headers. xdg-shell interfaces are
// defined here; core interfaces come from the library. Windows are real
// xdg_toplevel surfaces (no Xwayland): the macOS window chrome is the only
// decoration, move/resize use xdg_toplevel_move/resize, input comes from
// wl_pointer/wl_keyboard, frames are wl_shm XRGB8888 buffers.
// Known Wayland limits, by design: a client cannot know or set its global
// position, so host-side moves are visual only and guest coordinates keep
// following the descriptor stream; clipboard stays on the existing
// wl-copy/wl-paste/Klipper path in the services layer.
struct WlInterface{const char* name;int version;int method_count;const void* methods;int event_count;const void* events;};
struct WlMessage{const char* name;const char* signature;const WlInterface** types;};
struct WlArray{size_t size;size_t alloc;void* data;};
using WlProxy=void; using WlDisplay=void;
struct WlApi{
 void* lib=nullptr;
 WlDisplay* (*display_connect)(const char*)=nullptr;
 void (*display_disconnect)(WlDisplay*)=nullptr;
 int (*display_roundtrip)(WlDisplay*)=nullptr;
 int (*display_dispatch)(WlDisplay*)=nullptr;
 int (*display_dispatch_pending)(WlDisplay*)=nullptr;
 int (*display_flush)(WlDisplay*)=nullptr;
 int (*display_get_fd)(WlDisplay*)=nullptr;
 int (*display_prepare_read)(WlDisplay*)=nullptr;
 int (*display_read_events)(WlDisplay*)=nullptr;
 void (*display_cancel_read)(WlDisplay*)=nullptr;
 WlProxy* (*proxy_marshal_flags)(WlProxy*,uint32_t,const WlInterface*,uint32_t,uint32_t,...)=nullptr;
 int (*proxy_add_listener)(WlProxy*,void(**)(void),void*)=nullptr;
 void (*proxy_destroy)(WlProxy*)=nullptr;
 const WlInterface *compositor_i=nullptr,*shm_i=nullptr,*seat_i=nullptr,
   *surface_i=nullptr,*buffer_i=nullptr,*callback_i=nullptr,*registry_i=nullptr,
   *pointer_i=nullptr,*keyboard_i=nullptr,*shm_pool_i=nullptr,*output_i=nullptr;
 template<typename T> bool sym(T& fn,const char* n){fn=reinterpret_cast<T>(dlsym(lib,n));return fn!=nullptr;}
 bool load(std::string& err){
   lib=dlopen("libwayland-client.so.0",RTLD_NOW|RTLD_LOCAL);
   if(!lib){err="libwayland-client.so.0 not found";return false;}
   bool ok=sym(display_connect,"wl_display_connect")&&sym(display_disconnect,"wl_display_disconnect")
     &&sym(display_roundtrip,"wl_display_roundtrip")
     &&sym(display_dispatch,"wl_display_dispatch")&&sym(display_dispatch_pending,"wl_display_dispatch_pending")
     &&sym(display_flush,"wl_display_flush")&&sym(display_get_fd,"wl_display_get_fd")
     &&sym(display_prepare_read,"wl_display_prepare_read")&&sym(display_read_events,"wl_display_read_events")
     &&sym(display_cancel_read,"wl_display_cancel_read")&&sym(proxy_marshal_flags,"wl_proxy_marshal_flags")
     &&sym(proxy_add_listener,"wl_proxy_add_listener")&&sym(proxy_destroy,"wl_proxy_destroy");
   auto iface=[this](const WlInterface*& dst,const char* n){
     dst=static_cast<const WlInterface*>(dlsym(lib,n));return dst!=nullptr;};
   ok=ok&&iface(compositor_i,"wl_compositor_interface")&&iface(shm_i,"wl_shm_interface")
     &&iface(seat_i,"wl_seat_interface")&&iface(surface_i,"wl_surface_interface")
     &&iface(buffer_i,"wl_buffer_interface")&&iface(callback_i,"wl_callback_interface")
     &&iface(registry_i,"wl_registry_interface")&&iface(pointer_i,"wl_pointer_interface")
     &&iface(keyboard_i,"wl_keyboard_interface")&&iface(shm_pool_i,"wl_shm_pool_interface");
   iface(output_i,"wl_output_interface");  // optional: per-monitor scale
   if(!ok)err="libwayland-client missing required symbols/interfaces";
   return ok;
 }
 // wl_display_get_registry is a header inline, not a library symbol:
 // wl_display.get_registry is request opcode 1.
 WlProxy* display_get_registry(WlDisplay* dpy){
   return proxy_marshal_flags(reinterpret_cast<WlProxy*>(dpy),1,registry_i,1,0,nullptr);
 }
};
// xdg-shell interface definitions (stable protocol, version 2+).
const WlInterface* wl_no_types[]={nullptr,nullptr,nullptr,nullptr};
struct XdgInterfaces{
 WlInterface wm_base{"xdg_wm_base",2,4,nullptr,1,nullptr};
 WlInterface surface{"xdg_surface",2,5,nullptr,1,nullptr};
 WlInterface toplevel{"xdg_toplevel",2,14,nullptr,2,nullptr};
 WlInterface frac_mgr{"wp_fractional_scale_manager_v1",1,2,nullptr,0,nullptr};
 WlInterface frac{"wp_fractional_scale_v1",1,1,nullptr,1,nullptr};
 WlInterface viewporter{"wp_viewporter",1,2,nullptr,0,nullptr};
 WlInterface viewport{"wp_viewport",1,3,nullptr,0,nullptr};
 WlInterface xdg_output_mgr{"zxdg_output_manager_v1",3,2,nullptr,0,nullptr};
 WlInterface xdg_output{"zxdg_output_v1",3,1,nullptr,5,nullptr};
 WlInterface ti_mgr{"zwp_text_input_manager_v3",1,2,nullptr,0,nullptr};
 WlInterface ti{"zwp_text_input_v3",1,8,nullptr,6,nullptr};
 WlMessage frac_mgr_methods[2]; WlMessage frac_methods[1]; WlMessage frac_events[1];
 WlMessage viewporter_methods[2]; WlMessage viewport_methods[3];
 WlMessage xdg_output_mgr_methods[2]; WlMessage xdg_output_methods[1];
 WlMessage xdg_output_events[5];
 WlMessage ti_mgr_methods[2]; WlMessage ti_methods[8]; WlMessage ti_events[6];
 const WlInterface* t_frac[4]; const WlInterface* t_viewport[4];
 const WlInterface* t_xdg_output[4]; const WlInterface* t_ti[4];
 WlMessage wm_base_methods[4]; WlMessage wm_base_events[1];
 WlMessage surface_methods[5]; WlMessage surface_events[1];
 WlMessage toplevel_methods[14]; WlMessage toplevel_events[2];
 const WlInterface* t_surface[4]; const WlInterface* t_toplevel[4];
 const WlInterface* t_seat[4]; const WlInterface* t_wl_surface[4];
 explicit XdgInterfaces(const WlApi& api){
   t_surface[0]=&surface;t_surface[1]=t_surface[2]=t_surface[3]=nullptr;
   t_toplevel[0]=&toplevel;t_toplevel[1]=t_toplevel[2]=t_toplevel[3]=nullptr;
   t_seat[0]=api.seat_i;t_seat[1]=t_seat[2]=t_seat[3]=nullptr;
   t_wl_surface[0]=api.surface_i;t_wl_surface[1]=t_wl_surface[2]=t_wl_surface[3]=nullptr;
   wm_base_methods[0]={"destroy","",wl_no_types};
   wm_base_methods[1]={"create_positioner","n",wl_no_types};
   wm_base_methods[2]={"get_xdg_surface","no",t_surface};
   wm_base_methods[3]={"pong","u",wl_no_types};
   wm_base_events[0]={"ping","u",wl_no_types};
   wm_base.methods=wm_base_methods;wm_base.events=wm_base_events;
   t_frac[0]=&frac;t_frac[1]=t_frac[2]=t_frac[3]=nullptr;
   t_viewport[0]=&viewport;t_viewport[1]=t_viewport[2]=t_viewport[3]=nullptr;
   frac_mgr_methods[0]={"destroy","",wl_no_types};
   frac_mgr_methods[1]={"get_fractional_scale","no",t_frac};
   frac_mgr.methods=frac_mgr_methods;
   frac_methods[0]={"destroy","",wl_no_types};frac.methods=frac_methods;
   frac_events[0]={"preferred_scale","u",wl_no_types};frac.events=frac_events;
   viewporter_methods[0]={"destroy","",wl_no_types};
   viewporter_methods[1]={"get_viewport","no",t_viewport};
   viewporter.methods=viewporter_methods;
   viewport_methods[0]={"destroy","",wl_no_types};
   viewport_methods[1]={"set_source","ffff",wl_no_types};
   viewport_methods[2]={"set_destination","ii",wl_no_types};
   viewport.methods=viewport_methods;
   t_xdg_output[0]=&xdg_output;t_xdg_output[1]=t_xdg_output[2]=t_xdg_output[3]=nullptr;
   xdg_output_mgr_methods[0]={"destroy","",wl_no_types};
   xdg_output_mgr_methods[1]={"get_xdg_output","no",t_xdg_output};
   xdg_output_mgr.methods=xdg_output_mgr_methods;
   xdg_output_methods[0]={"destroy","",wl_no_types};
   xdg_output.methods=xdg_output_methods;
   xdg_output_events[0]={"logical_position","ii",wl_no_types};
   xdg_output_events[1]={"logical_size","ii",wl_no_types};
   xdg_output_events[2]={"done","",wl_no_types};
   xdg_output_events[3]={"name","s",wl_no_types};
   xdg_output_events[4]={"description","s",wl_no_types};
   xdg_output.events=xdg_output_events;
   // text-input-v3: host IME composition. Only commit_string is
   // forwarded (as guest unicode keys); preedit is not rendered in
   // the guest window yet.
   t_ti[0]=&ti;t_ti[1]=t_ti[2]=t_ti[3]=nullptr;
   ti_mgr_methods[0]={"destroy","",wl_no_types};
   ti_mgr_methods[1]={"get_text_input","no",t_ti};
   ti_mgr.methods=ti_mgr_methods;
   ti_methods[0]={"destroy","",wl_no_types};
   ti_methods[1]={"enable","",wl_no_types};
   ti_methods[2]={"disable","",wl_no_types};
   ti_methods[3]={"set_surrounding_text","sii",wl_no_types};
   ti_methods[4]={"set_text_change_cause","u",wl_no_types};
   ti_methods[5]={"set_content_type","uu",wl_no_types};
   ti_methods[6]={"set_cursor_rectangle","iiii",wl_no_types};
   ti_methods[7]={"commit","",wl_no_types};
   ti.methods=ti_methods;
   ti_events[0]={"enter","o",t_wl_surface};
   ti_events[1]={"leave","o",t_wl_surface};
   ti_events[2]={"preedit_string","?sii",wl_no_types};
   ti_events[3]={"commit_string","?s",wl_no_types};
   ti_events[4]={"delete_surrounding_text","uu",wl_no_types};
   ti_events[5]={"done","u",wl_no_types};
   ti.events=ti_events;
   surface_methods[0]={"destroy","",wl_no_types};
   surface_methods[1]={"get_toplevel","n",t_toplevel};
   surface_methods[2]={"get_popup","noo",t_surface};
   surface_methods[3]={"set_window_geometry","iiii",wl_no_types};
   surface_methods[4]={"ack_configure","u",wl_no_types};
   surface_events[0]={"configure","u",wl_no_types};
   surface.methods=surface_methods;surface.events=surface_events;
   toplevel_methods[0]={"destroy","",wl_no_types};
   toplevel_methods[1]={"set_parent","?o",t_toplevel};
   toplevel_methods[2]={"set_title","s",wl_no_types};
   toplevel_methods[3]={"set_app_id","s",wl_no_types};
   toplevel_methods[4]={"show_window_menu","ouii",t_seat};
   toplevel_methods[5]={"move","ou",t_seat};
   toplevel_methods[6]={"resize","ouu",t_seat};
   toplevel_methods[7]={"set_max_size","ii",wl_no_types};
   toplevel_methods[8]={"set_min_size","ii",wl_no_types};
   toplevel_methods[9]={"set_maximized","",wl_no_types};
   toplevel_methods[10]={"unset_maximized","",wl_no_types};
   toplevel_methods[11]={"set_fullscreen","?o",wl_no_types};
   toplevel_methods[12]={"unset_fullscreen","",wl_no_types};
   toplevel_methods[13]={"set_minimized","",wl_no_types};
   toplevel_events[0]={"configure","iia",wl_no_types};
   toplevel_events[1]={"close","",wl_no_types};
   toplevel.methods=toplevel_methods;toplevel.events=toplevel_events;
 }
};
uint32_t evdev_to_vk(uint32_t code){
 // evdev key codes (linux/input-event-codes.h) -> Windows VK, for the
 // keys the guest keycode map understands.
 switch(code){
  case 30:return 'A';case 48:return 'B';case 46:return 'C';case 32:return 'D';
  case 18:return 'E';case 33:return 'F';case 34:return 'G';case 35:return 'H';
  case 23:return 'I';case 36:return 'J';case 37:return 'K';case 38:return 'L';
  case 50:return 'M';case 49:return 'N';case 24:return 'O';case 25:return 'P';
  case 16:return 'Q';case 19:return 'R';case 31:return 'S';case 20:return 'T';
  case 22:return 'U';case 47:return 'V';case 17:return 'W';case 45:return 'X';
  case 21:return 'Y';case 44:return 'Z';
  case 2:return '1';case 3:return '2';case 4:return '3';case 5:return '4';
  case 6:return '5';case 7:return '6';case 8:return '7';case 9:return '8';
  case 10:return '9';case 11:return '0';
  case 28:return 0x0d;case 15:return 0x09;case 57:return 0x20;case 14:return 0x08;
  case 1:return 0x1b;case 125:case 126:return 0x5b;
  case 42:return 0xa0;case 54:return 0xa1;case 56:case 100:return 0xa4;
  case 29:case 97:return 0xa2;
  case 105:return 0x25;case 106:return 0x27;case 108:return 0x28;case 103:return 0x26;
  case 111:return 0x2e;case 102:return 0x24;case 107:return 0x23;
  case 104:return 0x21;case 109:return 0x22;
  case 12:return 0xbd;case 13:return 0xbb;case 26:return 0xdb;case 27:return 0xdd;
  case 39:return 0xba;case 40:return 0xde;case 41:return 0xc0;case 43:return 0xdc;
  case 51:return 0xbc;case 52:return 0xbe;case 53:return 0xbf;
  // Japanese keyboard: hankaku/zenkaku, henkan, muhenkan, katakana,
  // hiragana -> guest IME toggle keys (eisu/kana) via private VKs.
  case 85:case 92:case 90:case 91:case 93:return 0xf1;case 94:return 0xf0;
  case 124:return 0xf2;case 89:return 0xf3; // yen / ro(underscore)
  case 58:return 0x14; // caps lock
  case 110:return 0x2d; // insert
  // Numpad: without these, numpad digits/operators returned 0 and
  // wl_keyboard_key dropped them as unmapped (Calculator numpad dead
  // while the main row worked).
  case 82:return 0x60;case 79:return 0x61;case 80:return 0x62;
  case 81:return 0x63;case 75:return 0x64;case 76:return 0x65;
  case 77:return 0x66;case 71:return 0x67;case 72:return 0x68;
  case 73:return 0x69;case 55:return 0x6a;case 78:return 0x6b;
  case 74:return 0x6d;case 83:return 0x6e;case 98:return 0x6f;
  case 96:return 0x0d; // numpad enter
  case 59:return 0x70;case 60:return 0x71;case 61:return 0x72;
  case 62:return 0x73;case 63:return 0x74;case 64:return 0x75;
  case 65:return 0x76;case 66:return 0x77;case 67:return 0x78;
  case 68:return 0x79;case 87:return 0x7a;case 88:return 0x7b;
  default:return 0;
 }
}
}
namespace lsm::compositor {
uint32_t vk_to_mac_keycode(uint32_t vk) noexcept {
 switch(vk){
  case 'A':return 0x00;case 'S':return 0x01;case 'D':return 0x02;case 'F':return 0x03;case 'H':return 0x04;case 'G':return 0x05;
  case 'Z':return 0x06;case 'X':return 0x07;case 'C':return 0x08;case 'V':return 0x09;case 'B':return 0x0B;case 'Q':return 0x0C;
  case 'W':return 0x0D;case 'E':return 0x0E;case 'R':return 0x0F;case 'Y':return 0x10;case 'T':return 0x11;case '1':return 0x12;
  case '2':return 0x13;case '3':return 0x14;case '4':return 0x15;case '6':return 0x16;case '5':return 0x17;case '9':return 0x19;
  case '7':return 0x1A;case '8':return 0x1C;case '0':return 0x1D;case 'O':return 0x1F;case 'U':return 0x20;case 'I':return 0x22;
  case 'P':return 0x23;case 'L':return 0x25;case 'J':return 0x26;case 'K':return 0x28;case 'N':return 0x2D;case 'M':return 0x2E;
  case 0x0d:return 0x24;case 0x09:return 0x30;case 0x20:return 0x31;case 0x08:return 0x33;case 0x1b:return 0x35;
  case 0x5b:return 0x37;case 0x10:case 0xa0:return 0x38;case 0x12:case 0xa4:return 0x3A;case 0x11:case 0xa2:return 0x3B;
  case 0x25:return 0x7B;case 0x27:return 0x7C;case 0x28:return 0x7D;case 0x26:return 0x7E;case 0x2e:return 0x75;
  // Punctuation row: without these, - (=ー in Japanese input), =,
  // brackets, ; ' ` \ , . / produced mac_keycode 0xFF and were
  // silently dropped by the guest.
  case 0xbd:return 0x1B;case 0xbb:return 0x18;case 0xdb:return 0x21;
  case 0xdd:return 0x1E;case 0xba:return 0x29;case 0xde:return 0x27;
  case 0xc0:return 0x32;case 0xdc:return 0x2A;case 0xbc:return 0x2B;
  case 0xbe:return 0x2F;case 0xbf:return 0x2C;
  case 0x14:return 0x39; // caps lock
  case 0x2d:return 0x72; // insert -> help
  case 0x60:return 0x52;case 0x61:return 0x53;case 0x62:return 0x54;
  case 0x63:return 0x55;case 0x64:return 0x56;case 0x65:return 0x57;
  case 0x66:return 0x58;case 0x67:return 0x59;case 0x68:return 0x5B;
  case 0x69:return 0x5C;case 0x6a:return 0x43;case 0x6b:return 0x45;
  case 0x6d:return 0x4E;case 0x6e:return 0x41;case 0x6f:return 0x4B;
  case 0x24:return 0x73;case 0x23:return 0x77; // home/end
  case 0x21:return 0x74;case 0x22:return 0x79; // pgup/pgdn
  case 0x70:return 0x7A;case 0x71:return 0x78;case 0x72:return 0x63;
  case 0x73:return 0x76;case 0x74:return 0x60;case 0x75:return 0x61;
  case 0x76:return 0x62;case 0x77:return 0x64;case 0x78:return 0x65;
  case 0x79:return 0x6D;case 0x7a:return 0x67;case 0x7b:return 0x6F;
  case 0xf0:return 0x66;case 0xf1:return 0x68; // eisu / kana (guest IME)
  case 0xf2:return 0x5D;case 0xf3:return 0x5E; // JIS yen / underscore
  default:return 0xFF;
 }
}

namespace {
std::string slug_id(std::string v){
 for(char&c:v)if(!(std::isalnum((unsigned char)c)||c=='.'||c=='-'||c=='_'))c='-';
 return v;
}
std::string app_id_for(const std::string& identity){
 return identity.empty()?"lsm-mac-app":"lsm-"+slug_id(identity);
}
// Icon path from the app's desktop entry (apps-sync writes Icon= there);
// fall back to the generic LSM icon next to the Manager assets.
std::string icon_path_for(const std::string& app_id){
 const char* home=std::getenv("HOME");if(!home)return "";
 std::string desktop=std::string(home)+"/.local/share/applications/"+app_id+".desktop";
 std::ifstream f(desktop);std::string line;
 while(std::getline(f,line))
   if(line.rfind("Icon=",0)==0)return line.substr(5);
 std::string generic=std::string(home)+"/.local/share/lsm/manager/lsm.png";
 std::ifstream g(generic);return g?generic:"";
}
// Decode a PNG to _NET_WM_ICON cardinals (w,h,ARGB...) via libpng's
// simplified API, loaded dynamically like libX11/libwayland.
std::vector<unsigned long> png_to_net_wm_icon(const std::string& path){
 std::vector<unsigned long> out;
 if(path.empty())return out;
 void* lib=dlopen("libpng16.so.16",RTLD_NOW|RTLD_LOCAL);
 if(!lib)lib=dlopen("libpng.so",RTLD_NOW|RTLD_LOCAL);
 if(!lib)return out;
 struct PngImage{void* opaque;uint32_t version,width,height,format,flags,colormap_entries;
   uint32_t warning_or_error;char message[64];};
 auto begin=reinterpret_cast<int(*)(PngImage*,const char*)>(dlsym(lib,"png_image_begin_read_from_file"));
 auto finish=reinterpret_cast<int(*)(PngImage*,void*,void*,int32_t,void*)>(dlsym(lib,"png_image_finish_read"));
 auto free_img=reinterpret_cast<void(*)(PngImage*)>(dlsym(lib,"png_image_free"));
 if(!begin||!finish||!free_img)return out;
 PngImage img{};img.version=1; // PNG_IMAGE_VERSION
 if(!begin(&img,path.c_str()))return out;
 img.format=0x03; // PNG_FORMAT_BGRA
 std::vector<uint8_t> pixels(static_cast<size_t>(img.width)*img.height*4);
 if(!finish(&img,nullptr,pixels.data(),static_cast<int32_t>(img.width*4),nullptr)){
   free_img(&img);return out;
 }
 out.push_back(img.width);out.push_back(img.height);
 for(size_t i=0;i<pixels.size();i+=4){
   uint32_t b=pixels[i],g=pixels[i+1],r=pixels[i+2],a=pixels[i+3];
   out.push_back((static_cast<unsigned long>(a)<<24)|(r<<16)|(g<<8)|b);
 }
 free_img(&img);
 return out;
}
} // namespace
struct RootlessCompositor::Impl{
 struct Entry{
   proto::WindowDescriptor desc{}; std::string title; Window win=0; GC gc=nullptr; void* xic=nullptr;
   std::vector<uint8_t> pixels; uint32_t pw=0,ph=0,stride=0; uint64_t frames=0; int client_w=0,client_h=0;
   int requested_w=0,requested_h=0; std::chrono::steady_clock::time_point resize_sent{};
   int client_x=0,client_y=0,requested_x=0,requested_y=0;
   std::chrono::steady_clock::time_point move_sent{};
   WlProxy *wl_surface=nullptr,*xdg_surface=nullptr,*xdg_toplevel=nullptr;
   WlProxy *wl_fractional=nullptr,*wl_viewport=nullptr;
   double host_scale=0,zoom=1;
   bool wl_configured=false,wl_activated=false,frac_received=false;
   bool wl_maximized=false,wl_fullscreen=false,host_sized=false;
   bool x_maximized=false,x_fullscreen=false;
   // Guest window resized to the host aspect for fullscreen/maximized
   // (see apply_host_fs_state); fs_aspect_* is the last aspect sent.
   bool fs_guest_applied=false;int fs_aspect_w=0,fs_aspect_h=0;
   bool host_minimized=false,guest_minimized=false;
   bool parented=false; // set_parent / WM_TRANSIENT_FOR applied
   std::string monitor;
   std::string identity; // guest bundle ID
   std::string app_id;   // lsm-<bundle> matching the desktop entry
   std::vector<WlProxy*> wl_outputs; // outputs this surface is on (enter/leave)
   // Reusable wl_shm double buffers: creating a memfd+pool+buffer per
   // frame cost more than the frame copy at 30+ fps.
   struct WlBuf{int fd=-1;void* map=nullptr;size_t size=0;WlProxy* buffer=nullptr;
     uint32_t pw=0,ph=0,stride=0;bool busy=false;
     // Rows changed since this buffer was last presented; only the
     // union needs copying on reuse instead of the whole frame.
     uint32_t pend_y=0,pend_h=0;bool pend_valid=false;};
   // Three buffers, not two: KWin holds one for scanout and one
   // pending commit, so with two the third frame in a burst was
   // dropped at present (retained frame advanced, screen did not).
   WlBuf wl_bufs[3]; int wl_buf_next=0;
   uint32_t last_dirty_y=0,last_dirty_h=0;
   int drawn_w=0,drawn_h=0; // X11 client size at last full draw
   std::vector<uint8_t> x_scale_buf; // reused X11 scaled-draw buffer
   uint32_t pend_shift_y=0,pend_shift_h=0;bool pend_shift_valid=false;
   // Banded frame whose count_frame band arrived deferred: count
   // it only when the final band actually commits.
   bool pend_present_count=false;
   bool needs_full_frame=true;
   bool host_placed=false;
   uint32_t wl_damage_y=0,wl_damage_h=0;
   // Double-click tracking + coalesced mouse-move (latest only, flushed
   // at ~125 Hz and before any button/key/scroll so clicks never queue
   // behind a move flood in the guest).
   std::chrono::steady_clock::time_point last_press{};int last_press_x=0,last_press_y=0;
   uint32_t last_press_button=99;uint16_t last_click_count=1;
   bool move_pending=false;proto::InputMouseMoveEvent pending_move{};
   // Button whose press was consumed locally (traffic light / title-bar
   // drag / edge resize); its release must not reach the guest as a
   // stray mouse-up. Wayland evdev code (0x110...) or X11 button no.
   uint32_t consumed_press_button=0;
   std::chrono::steady_clock::time_point move_flushed{};
 };
 InputCallbacks cb; XApi x; XRandRApi xrr; Display* dpy=nullptr; int screen=0;
 Visual* x_argb_visual=nullptr; int x_argb_depth=0; unsigned long x_argb_cmap=0; Atom wm_delete=0,wm_protocols=0; void* xim=nullptr;
 std::vector<MonitorInfo> monitor_list;
 double global_x_scale=1.0; bool x_is_xwayland=false;
 std::chrono::steady_clock::time_point x_poll_at{};
 unsigned int x_held_keycode=0;
 std::unordered_set<unsigned int> x_suppressed_releases; // IM-consumed presses
 std::atomic<bool> running{false}; std::thread pump; mutable std::recursive_mutex mu;
 std::atomic<bool> windows_visible{true}; // false in Desktop mode
 std::unordered_map<uint64_t,Entry> wins; std::unordered_map<Window,uint64_t> by_win;
 std::atomic<float> scale{1.0f},density{1.0f};
 // dirty_y/dirty_h are in guest-frame pixels; dirty_h==0 means the
 // whole frame. Putting only the dirty rows through XPutImage is the
 // X11 frame-rate lever: a full-frame put ships ~3.3 MB through the
 // X socket (plus Xwayland's copy) even when only the text area moved.
 bool draw_locked(Entry& e,uint32_t dirty_y=0,uint32_t dirty_h=0){
   if(!dpy||!e.win||e.pixels.empty()||e.pw==0||e.ph==0)return false;
   // Scale the guest frame to the host window size (manual scale / guest
   // density mismatch); nearest-neighbour keeps text edges crisp.
   int tw=e.client_w>0?e.client_w:static_cast<int>(e.pw);
   int th=e.client_h>0?e.client_h:static_cast<int>(e.ph);
   if(host_scaled(e)&&e.desc.bounds.width>0&&e.desc.bounds.height>0){
     double fit=host_fit_scale(e);
     tw=std::max(1,static_cast<int>(std::lround(e.desc.bounds.width*fit)));
     th=std::max(1,static_cast<int>(std::lround(e.desc.bounds.height*fit)));
   }
   if(dirty_h==0||dirty_y>=e.ph||e.drawn_w!=tw||e.drawn_h!=th){
     dirty_y=0;dirty_h=e.ph;
   }
   dirty_h=std::min(dirty_h,e.ph-dirty_y);
   // Destination row span covering the dirty source rows.
   int dy0=static_cast<int>(static_cast<uint64_t>(dirty_y)*th/e.ph);
   int dy1=static_cast<int>((static_cast<uint64_t>(dirty_y+dirty_h)*th+e.ph-1)/e.ph);
   dy1=std::clamp(dy1,dy0+1,th);
   char* copy=nullptr;uint32_t iw=e.pw,ih=static_cast<uint32_t>(dy1-dy0);
   int istride=static_cast<int>(e.stride);
   if(tw<=static_cast<int>(e.pw)&&th<=static_cast<int>(e.ph)&&
      static_cast<int>(e.pw)-tw<=1&&static_cast<int>(e.ph)-th<=1){
     // 1:1 (within 1 px rounding between guest capture size and the
     // X window size): zero-copy put of the dirty rows, cropping at
     // most one edge pixel. The rounding mismatch used to fall into
     // the per-pixel NN scale below for the whole dirty span, which
     // is the density-1.65 X11 frame-rate cliff.
     dy0=static_cast<int>(dirty_y);ih=dirty_h;
     copy=reinterpret_cast<char*>(e.pixels.data()+
         static_cast<size_t>(dy0)*e.stride);
   }else{
     // Reused scale buffer: malloc/free of a multi-MB span per frame
     // churned mmap/arena under the compositor lock.
     size_t need=static_cast<size_t>(tw)*ih*4;
     if(e.x_scale_buf.size()<need)e.x_scale_buf.resize(need);
     copy=reinterpret_cast<char*>(e.x_scale_buf.data());
     uint32_t ystep=static_cast<uint32_t>(
         (static_cast<uint64_t>(e.ph)<<16)/static_cast<uint32_t>(th));
     if(tw==static_cast<int>(e.pw)){
       // Equal width, different height: row-mapped memcpy, no
       // per-pixel work.
       for(int y=dy0;y<dy1;++y){
         uint32_t sy=std::min<uint32_t>(e.ph-1,
             static_cast<uint32_t>((static_cast<uint64_t>(y)*ystep)>>16));
         std::memcpy(copy+static_cast<size_t>(y-dy0)*tw*4,
             &e.pixels[static_cast<size_t>(sy)*e.stride],
             static_cast<size_t>(tw)*4);
       }
     }else{
       // Fixed-point source steps: the old per-pixel integer division
       // (xx*pw/tw) cost more than the copy itself at density 1.65.
       uint32_t xstep=static_cast<uint32_t>(
           (static_cast<uint64_t>(e.pw)<<16)/static_cast<uint32_t>(tw));
       for(int y=dy0;y<dy1;++y){
         uint32_t sy=std::min<uint32_t>(e.ph-1,
             static_cast<uint32_t>((static_cast<uint64_t>(y)*ystep)>>16));
         const uint32_t* src=reinterpret_cast<const uint32_t*>(
             &e.pixels[static_cast<size_t>(sy)*e.stride]);
         uint32_t* dst=reinterpret_cast<uint32_t*>(
             copy+static_cast<size_t>(y-dy0)*tw*4);
         uint32_t acc=0;
         for(int xx=0;xx<tw;++xx){
           dst[xx]=src[std::min<uint32_t>(e.pw-1,acc>>16)];
           acc+=xstep;
         }
       }
     }
     iw=static_cast<uint32_t>(tw);istride=tw*4;
   }
   XImage* img=x.create_image(dpy,x_argb_visual?x_argb_visual:x.default_visual(dpy,screen),
       static_cast<unsigned>(x_argb_visual?x_argb_depth:x.default_depth(dpy,screen)),ZPixmap,0,copy,iw,ih,32,istride);
   if(!img)return false;
   x.put_image(dpy,e.win,e.gc,img,0,0,host_offset_x(e),dy0+host_offset_y(e),iw,ih);
   img->data=nullptr; // buffer owned by the entry, never by XImage
   x.destroy_image(img); x.flush(dpy);
   e.drawn_w=tw;e.drawn_h=th;
   return true;
 }
 // ---- Native Wayland backend state/methods ----
 std::string backend_pref="auto",active_backend,started_pref,backend_note;
 std::string scale_pref="auto";
 std::atomic<double> detected_host_scale{1.0},guest_density_v{1.0};
 std::atomic<uint64_t> presented_total_v{0};
 std::atomic<uint64_t> present_rejected_v{0};
 std::atomic<uint64_t> wl_buffer_busy_drops_v{0};
 std::atomic<bool> ime_active_v{false};
 // Physical-input diagnostics (see PhysicalInputStats). Atomics so
 // stream/status can read them without the compositor lock; the
 // last-event triple is updated under mu by note_physical().
 struct PhysCounters{
   std::atomic<uint64_t> wl_pointer_enter{0},wl_pointer_leave{0},
     wl_pointer_motion{0},wl_pointer_button{0},wl_pointer_axis{0},
     wl_keyboard_enter{0},wl_keyboard_leave{0},wl_keyboard_key{0},
     wl_keyboard_modifiers{0},wl_seat_capabilities_events{0},
     wl_button_forwarded{0},wl_button_consumed_traffic_light{0},
     wl_button_consumed_move_resize{0},wl_button_dropped_no_window{0},
     wl_button_release_swallowed{0},wl_key_forwarded{0},
     wl_key_dropped_no_window{0},wl_key_dropped_preedit{0},
     wl_key_dropped_unmapped{0},wl_key_release_swallowed{0},
     wl_text_commit_forwarded{0},wl_leave_stale_ignored{0},
     x11_button{0},x11_key{0},x11_motion{0},x11_focus_in{0},
     x11_focus_out{0},x11_button_forwarded{0},x11_key_forwarded{0},
     x11_button_consumed_traffic_light{0},
     x11_button_release_swallowed{0},x11_key_dropped_unmapped{0},
     x11_text_commit_forwarded{0};
   std::atomic<uint32_t> wl_seat_capabilities{0};
   std::atomic<uint64_t> last_unix_ms{0},last_window_id{0};
   std::atomic<int> last_kind{0};
 };
 PhysCounters phys;
 enum PhysKind{PK_NONE=0,PK_WL_POINTER_ENTER,PK_WL_POINTER_LEAVE,
   PK_WL_POINTER_MOTION,PK_WL_POINTER_BUTTON,PK_WL_POINTER_AXIS,
   PK_WL_KEYBOARD_ENTER,PK_WL_KEYBOARD_LEAVE,PK_WL_KEYBOARD_KEY,
   PK_WL_TEXT_COMMIT,PK_X11_BUTTON,PK_X11_KEY,PK_X11_MOTION,
   PK_X11_FOCUS_IN,PK_X11_FOCUS_OUT,PK_X11_TEXT_COMMIT};
 void note_physical(int kind,uint64_t window_id){
   phys.last_kind=kind;phys.last_window_id=window_id;
   phys.last_unix_ms=static_cast<uint64_t>(
     std::chrono::duration_cast<std::chrono::milliseconds>(
       std::chrono::system_clock::now().time_since_epoch()).count());
 }
 std::unordered_set<uint32_t> wl_suppressed_keys; // press dropped
 double manual_scale() const {
   if(scale_pref=="auto")return 0;
   double v=std::atof(scale_pref.c_str());
   return v>=0.5&&v<=3.0?v:0;
 }
 double entry_host_scale(const Entry& e) const {
   return e.host_scale>0?e.host_scale:detected_host_scale.load();
 }
 // Host logical pixels per macOS point. Auto: 1 (window keeps point size,
 // compositor scales to the monitor; frame density matches via guest
 // HiDPI capture). Manual: window sized as if the monitor had that scale.
 double entry_zoom(Entry& e){
   double host=entry_host_scale(e),manual=manual_scale();
   if(use_wayland()){
     // Logical pixels per point: auto keeps the point size and the
     // compositor scales to the monitor; manual sizes as if that scale.
     e.zoom=manual>0?manual/host:1.0;
   }else if(x_is_xwayland){
     // Xwayland uses one global X-coordinate scale (Xft.dpi/96) for every
     // monitor: X pixels per point = desired scale / monitor scale *
     // global scale, so the logical size stays in points on any display.
     double g=global_x_scale>0?global_x_scale:host;
     e.zoom=(manual>0?manual:host)/host*g;
   }else{
     e.zoom=manual>0?manual:host;
   }
   return e.zoom;
 }
 // When the host window is maximized/fullscreen (or otherwise sized
 // by the host WM beyond what the guest display can provide), the
 // guest frame is scaled to the host client size instead of forcing
 // the host window back to the guest point size. This is what lets a
 // rootless window fill a 4K monitor whose logical size (2327x1309
 // at scale 1.65) exceeds the guest display's point size
 // (1848x1019 for a 3696x2038 HiDPI framebuffer): guest zoom alone
 // capped the window at ~79% of the monitor. Input coordinates use
 // the same effective zoom so clicks stay aligned when scaled.
 bool host_scaled(Entry& e){
   if(e.wl_maximized||e.wl_fullscreen||e.x_maximized||e.x_fullscreen)return true;
   if(!e.host_sized||e.client_w<=0||e.client_h<=0||
      e.desc.bounds.width<=0||e.desc.bounds.height<=0)return false;
   double base=entry_zoom(e);
   return std::abs(e.client_w-e.desc.bounds.width*base)>2||
          std::abs(e.client_h-e.desc.bounds.height*base)>2;
 }
 // Uniform aspect-preserving fit scale for host-scaled windows.
 // Stretching x/y independently distorted fixed-size windows badly
 // (Calculator fullscreen: traffic lights became wide ellipses,
 // measured 2026-12-08). Fit inside the host client size instead;
 // a guest-maximized 1848x1019 window on a 2327x1309 logical 4K
 // monitor fills the width and leaves only a small letterbox.
 double host_fit_scale(Entry& e){
   if(!host_scaled(e)||e.client_w<=0||e.client_h<=0||
      e.desc.bounds.width<=0||e.desc.bounds.height<=0)
     return entry_zoom(e);
   return std::min(static_cast<double>(e.client_w)/e.desc.bounds.width,
                   static_cast<double>(e.client_h)/e.desc.bounds.height);
 }
 double entry_zoom_x(Entry& e){return host_fit_scale(e);}
 double entry_zoom_y(Entry& e){return host_fit_scale(e);}
 int host_offset_x(Entry& e){
   if(!host_scaled(e))return 0;
   int w=static_cast<int>(std::lround(e.desc.bounds.width*host_fit_scale(e)));
   return std::max(0,(e.client_w-w)/2);
 }
 int host_offset_y(Entry& e){
   if(!host_scaled(e))return 0;
   int h=static_cast<int>(std::lround(e.desc.bounds.height*host_fit_scale(e)));
   return std::max(0,(e.client_h-h)/2);
 }
 // Fullscreen/maximized without margins or distortion: aspect-fit
 // alone letterboxes whenever the guest window aspect differs from
 // the host client aspect, and it always does -- macOS clamps a
 // maximized window to the visible frame (menu bar + Dock), so on a
 // 1848x1019 guest display the window is 1848x898 (aspect 2.06) and
 // a 16:9 host monitor got a ~14% vertical letterbox (measured
 // 2026-12-08). Instead the guest window itself is resized to the
 // largest rectangle of host aspect that fits the guest visible
 // frame, so the fit scale fills the client exactly. The agent
 // remembers the pre-fullscreen bounds; mode arg3: 1 = ensure this
 // aspect (arg1/arg2 = host client size), 2 = restore only.
 void send_maximize_mode(Entry& e,uint64_t id,int mode,int aw=0,int ah=0){
   if(!cb.on_window_action)return;
   proto::WindowActionEvent ae{};ae.window_id=id;
   ae.action=static_cast<uint32_t>(proto::WindowActionKind::Maximize);
   ae.arg1=aw;ae.arg2=ah;ae.arg3=mode;
   cb.on_window_action(ae);
   (void)e;
 }
 void apply_host_fs_state(Entry& e,uint64_t id,bool active,int aw,int ah){
   if(e.desc.style_flags&0x20)return; // transient/menu surface
   if(active&&aw>0&&ah>0){
     double aspect=static_cast<double>(aw)/ah;
     double sent=e.fs_aspect_h>0?static_cast<double>(e.fs_aspect_w)/e.fs_aspect_h:0;
     if(!e.fs_guest_applied||sent<=0||std::abs(aspect-sent)>0.005*sent){
       send_maximize_mode(e,id,1,aw,ah);
       e.fs_guest_applied=true;e.fs_aspect_w=aw;e.fs_aspect_h=ah;
     }
   }else if(!active&&e.fs_guest_applied){
     send_maximize_mode(e,id,2);
     e.fs_guest_applied=false;e.fs_aspect_w=e.fs_aspect_h=0;
   }
 }
 // Host monitor size for the green button, before the fullscreen
 // configure arrives with the exact client size.
 std::pair<int,int> entry_monitor_size(Entry& e){
   const MonitorInfo* best=nullptr;
   for(auto&m:monitor_list)if(m.name==e.monitor&&m.width>0&&m.height>0)best=&m;
   if(!best)for(auto&m:monitor_list)if(m.primary&&m.width>0&&m.height>0)best=&m;
   if(!best&&!monitor_list.empty())best=&monitor_list[0];
   if(best&&best->width>0&&best->height>0)return {best->width,best->height};
   return {e.client_w,e.client_h};
 }
 // Read _NET_WM_STATE into x_maximized/x_fullscreen and drive the
 // guest-aspect resize. Used on PropertyNotify and once after map
 // (a window already fullscreen before this backend started would
 // otherwise never report its state and the green button stuck).
 void x_read_wm_state_locked(Entry& e,uint64_t id){
   if(!dpy||!e.win||!x.get_window_property||!x.free_mem)return;
   Atom state=x.intern_atom(dpy,"_NET_WM_STATE",0);
   Atom full=x.intern_atom(dpy,"_NET_WM_STATE_FULLSCREEN",0);
   Atom maxh=x.intern_atom(dpy,"_NET_WM_STATE_MAXIMIZED_HORZ",0);
   Atom maxv=x.intern_atom(dpy,"_NET_WM_STATE_MAXIMIZED_VERT",0);
   Atom actual=0;int fmt=0;unsigned long nitems=0,after=0;
   unsigned char* prop=nullptr;
   int rc=x.get_window_property(dpy,e.win,state,0,64,0,4 /*XA_ATOM*/,
     &actual,&fmt,&nitems,&after,&prop);
   if(rc!=0||!prop)return;
   bool fs=false,mh=false,mv=false;
   auto* atoms=reinterpret_cast<Atom*>(prop);
   for(unsigned long i=0;i<nitems;++i){
     if(atoms[i]==full)fs=true;
     else if(atoms[i]==maxh)mh=true;
     else if(atoms[i]==maxv)mv=true;
   }
   x.free_mem(prop);
   bool was=e.x_maximized||e.x_fullscreen;
   e.x_fullscreen=fs;e.x_maximized=mh&&mv;
   bool active=e.x_maximized||e.x_fullscreen;
   if(active)e.host_sized=true;
   else if(was)e.host_sized=false;
   apply_host_fs_state(e,id,active,e.client_w,e.client_h);
 }
 void flush_move_locked(Entry& e){
   if(e.move_pending&&cb.on_mouse_move){cb.on_mouse_move(e.pending_move);}
   e.move_pending=false;e.move_flushed=std::chrono::steady_clock::now();
 }
 void queue_move_locked(Entry& e,const proto::InputMouseMoveEvent& me){
   e.pending_move=me;e.move_pending=true;
   if(std::chrono::steady_clock::now()-e.move_flushed>=std::chrono::milliseconds(8))
     flush_move_locked(e);
 }
 uint16_t click_count_locked(Entry& e,uint32_t button,int lx,int ly){
   auto now=std::chrono::steady_clock::now();
   // macOS double-click threshold defaults to ~500 ms. The distance
   // tolerance is in host logical pixels; at fractional scale a
   // 6 px box is only ~4 guest points and rejected real double
   // clicks with slight hand movement.
   bool again=e.last_press_button==button&&
     now-e.last_press<std::chrono::milliseconds(500)&&
     std::abs(lx-e.last_press_x)<12&&std::abs(ly-e.last_press_y)<12;
   e.last_click_count=again?static_cast<uint16_t>(e.last_click_count+1):1;
   e.last_press=now;e.last_press_x=lx;e.last_press_y=ly;e.last_press_button=button;
   return e.last_click_count;
 }
 // The release must carry the same click count as its press:
 // Finder/AppKit decide the double click on the mouse-up event's
 // clickState, so down(clicks=2)/up(clicks=1) never opened folders.
 uint16_t release_click_count_locked(Entry& e,uint32_t button){
   return e.last_press_button==button?e.last_click_count:1;
 }
 void note_detected_scale_locked(){
   // Detected scale follows the focused window's monitor, else the
   // first window, else the primary monitor.
   double v=0;
   for(auto&kv:wins)if(kv.second.desc.focused){v=entry_host_scale(kv.second);break;}
   if(v<=0)for(auto&kv:wins){v=entry_host_scale(kv.second);break;}
   if(v<=0)for(auto&m:monitor_list)if(m.primary){v=m.scale;break;}
   if(v<=0&&!monitor_list.empty())v=monitor_list[0].scale;
   if(v>0)detected_host_scale=v;
 }
 WlApi wl; std::unique_ptr<XdgInterfaces> xdg;
 WlDisplay* wl_dpy=nullptr;
 WlProxy *wl_registry=nullptr,*wl_compositor=nullptr,*wl_shm=nullptr,
   *wl_seat=nullptr,*xdg_wm=nullptr,*wl_pointer=nullptr,*wl_keyboard=nullptr;
 WlProxy *wl_frac_mgr=nullptr,*wl_viewporter=nullptr,*wl_xdg_output_mgr=nullptr;
 WlProxy *wl_ti_mgr=nullptr,*wl_ti=nullptr;
 std::string wl_ti_pending_commit;
 std::string wl_ti_preedit_text; // non-empty while host IME is composing
 struct WlOutputInfo{MonitorInfo mon;int mode_w=0,mode_h=0;int int_scale=1;
   uint32_t registry_name=0;WlProxy* xdg_output=nullptr;};
 std::unordered_map<WlProxy*,WlOutputInfo> wl_outputs_info;
 std::unordered_map<WlProxy*,WlProxy*> wl_xdg_to_output;
 void rebuild_monitor_list_locked(){
   monitor_list.clear();
   for(auto&kv:wl_outputs_info){
     MonitorInfo m=kv.second.mon;
     if(m.width<=0&&kv.second.mode_w>0){m.width=kv.second.mode_w;m.height=kv.second.mode_h;}
     if(kv.second.mode_w>0&&m.width>0)
       m.scale=std::clamp(static_cast<double>(kv.second.mode_w)/m.width,0.5,4.0);
     else if(kv.second.int_scale>0)m.scale=kv.second.int_scale;
     m.dpi=96.0*m.scale;
     if(m.name.empty())m.name="display";
     monitor_list.push_back(m);
   }
   std::sort(monitor_list.begin(),monitor_list.end(),
     [](const MonitorInfo&a,const MonitorInfo&b){return a.x<b.x||(a.x==b.x&&a.y<b.y);});
   if(!monitor_list.empty())monitor_list[0].primary=true;
   note_detected_scale_locked();
 }
 double wl_output_scale_of(WlProxy* out){
   auto it=wl_outputs_info.find(out);if(it==wl_outputs_info.end())return 0;
   auto&i=it->second;
   if(i.mode_w>0&&i.mon.width>0)
     return std::clamp(static_cast<double>(i.mode_w)/i.mon.width,0.5,4.0);
   return i.int_scale>0?i.int_scale:1.0;
 }
 void wl_apply_entry_output_locked(Entry& e){
   // Wayland gives no global window position: a surface spanning two
   // displays gets enter for both. Fractional preferred_scale is the
   // compositor's own majority-display decision, so once received it
   // wins over enter order; the monitor name is the entered output
   // whose scale matches it. Before that, last-entered output rules.
   if(e.frac_received){
     double best=1e9;
     for(WlProxy* out:e.wl_outputs){
       auto oi=wl_outputs_info.find(out);
       if(oi==wl_outputs_info.end())continue;
       double d=std::abs(wl_output_scale_of(out)-e.host_scale);
       if(d<best){best=d;e.monitor=oi->second.mon.name;}
     }
   }else{
     for(auto it=e.wl_outputs.rbegin();it!=e.wl_outputs.rend();++it){
       auto oi=wl_outputs_info.find(*it);
       if(oi==wl_outputs_info.end())continue;
       double sc=wl_output_scale_of(*it);
       if(sc>0)e.host_scale=sc;
       e.monitor=oi->second.mon.name;
       break;
     }
   }
   entry_zoom(e);note_detected_scale_locked();
 }
 std::unordered_map<WlProxy*,uint64_t> by_fractional;
 uint32_t wl_compositor_version=0,wl_seat_version=0,wl_wm_version=0;
 uint32_t wl_last_serial=0,wl_mods=0;
 uint64_t wl_pointer_window=0,wl_keyboard_window=0;
 int32_t wl_repeat_rate=0,wl_repeat_delay=0; // keys/sec, ms (repeat_info)
 uint32_t wl_held_key=0;std::chrono::steady_clock::time_point wl_held_since{},wl_repeat_at{};
 double wl_pointer_x=0,wl_pointer_y=0;
 std::unordered_map<WlProxy*,uint64_t> by_surface,by_xdg_surface,by_toplevel;
 struct WlBufferInfo{uint64_t id=0;int idx=0;};
 std::unordered_map<WlProxy*,WlBufferInfo> wl_buffers;
 bool use_wayland() const {return active_backend=="wayland";}
 WlProxy* wl_marshal(WlProxy* p,uint32_t op,const WlInterface* i,uint32_t v){
   return wl.proxy_marshal_flags(p,op,i,v,0,nullptr);
 }
 void wl_ti_maybe_create(){
   if(!wl_ti_mgr||!wl_seat||wl_ti)return;
   wl_ti=wl.proxy_marshal_flags(wl_ti_mgr,1,&xdg->ti,1,0,nullptr,wl_seat);
   if(!wl_ti)return;
   static void (*listener[])(void)={
     reinterpret_cast<void(*)(void)>(&Impl::wl_ti_enter),
     reinterpret_cast<void(*)(void)>(&Impl::wl_ti_leave),
     reinterpret_cast<void(*)(void)>(&Impl::wl_ti_preedit),
     reinterpret_cast<void(*)(void)>(&Impl::wl_ti_commit_string),
     reinterpret_cast<void(*)(void)>(&Impl::wl_ti_delete),
     reinterpret_cast<void(*)(void)>(&Impl::wl_ti_done)};
   wl.proxy_add_listener(wl_ti,listener,this);
   ime_active_v=true;
 }
 int wl_ti_cursor_x=0,wl_ti_cursor_y=0;
 void wl_ti_set_enabled(bool on){
   if(!wl_ti)return;
   wl.proxy_marshal_flags(wl_ti,on?1:2,nullptr,1,0);
   // Cursor rectangle anchors the IM candidate/preedit popup; without
   // updating it the popup sticks to the window's top-left corner.
   if(on)wl.proxy_marshal_flags(wl_ti,6,nullptr,1,0,
       wl_ti_cursor_x,wl_ti_cursor_y,1,1);
   wl.proxy_marshal_flags(wl_ti,7,nullptr,1,0);
   if(wl_dpy)wl.display_flush(wl_dpy);
 }
 void wl_ti_update_cursor_locked(int x,int y){
   wl_ti_cursor_x=std::max(0,x);wl_ti_cursor_y=std::max(0,y);
   if(!wl_ti||!wl_keyboard_window)return;
   wl.proxy_marshal_flags(wl_ti,6,nullptr,1,0,
       wl_ti_cursor_x,wl_ti_cursor_y,1,1);
   wl.proxy_marshal_flags(wl_ti,7,nullptr,1,0);
   if(wl_dpy)wl.display_flush(wl_dpy);
 }
 static void wl_ti_enter(void*,WlProxy*,WlProxy*){}
 static void wl_ti_leave(void* data,WlProxy*,WlProxy*){
   auto* self=static_cast<Impl*>(data);
   self->wl_ti_pending_commit.clear();self->wl_ti_preedit_text.clear();
 }
 static void wl_ti_preedit(void* data,WlProxy*,const char* text,int32_t,int32_t){
   // Track composition state: while preedit is non-empty the host IME
   // owns the keys, so wl_keyboard_key must not leak romaji to guest.
   static_cast<Impl*>(data)->wl_ti_preedit_text=text?text:"";
 }
 static void wl_ti_commit_string(void* data,WlProxy*,const char* text){
   auto* self=static_cast<Impl*>(data);
   self->wl_ti_pending_commit=text?text:"";
 }
 static void wl_ti_delete(void*,WlProxy*,uint32_t,uint32_t){}
 static void wl_ti_done(void* data,WlProxy*,uint32_t){
   auto* self=static_cast<Impl*>(data);
   if(!self->wl_ti_pending_commit.empty()&&self->wl_keyboard_window&&
      self->cb.on_input_text){
     ++self->phys.wl_text_commit_forwarded;
     self->note_physical(PK_WL_TEXT_COMMIT,self->wl_keyboard_window);
     self->cb.on_input_text(self->wl_keyboard_window,
                            self->wl_ti_pending_commit);
   }
   bool had_commit=!self->wl_ti_pending_commit.empty();
   self->wl_ti_pending_commit.clear();
   // A commit ends the composition (commit_string replaces the
   // preedit); do not let a preedit string that was never explicitly
   // cleared keep swallowing physical keys. A done that only carries
   // a preedit update must keep it: that is mid-composition.
   if(had_commit)self->wl_ti_preedit_text.clear();
 }
 static void wl_registry_global(void* data,WlProxy* reg,uint32_t name,
                                const char* iface,uint32_t version){
   auto* self=static_cast<Impl*>(data);std::string in=iface?iface:"";
   auto bind=[&](const WlInterface* i,uint32_t v)->WlProxy*{
     return self->wl.proxy_marshal_flags(reg,0,i,v,0,name,i->name,v,nullptr);};
   if(in=="wl_compositor"&&!self->wl_compositor){
     self->wl_compositor_version=std::min<uint32_t>(version,4);
     self->wl_compositor=bind(self->wl.compositor_i,self->wl_compositor_version);
   }else if(in=="wl_shm"&&!self->wl_shm){
     self->wl_shm=bind(self->wl.shm_i,1);
   }else if(in=="wl_seat"&&!self->wl_seat){
     self->wl_seat_version=std::min<uint32_t>(version,5);
     self->wl_seat=bind(self->wl.seat_i,self->wl_seat_version);
     static void (*seat_listener[])(void)={
       reinterpret_cast<void(*)(void)>(&Impl::wl_seat_caps),
       reinterpret_cast<void(*)(void)>(&Impl::wl_seat_name)};
     self->wl.proxy_add_listener(self->wl_seat,seat_listener,self);
     self->wl_ti_maybe_create();
   }else if(in=="wl_output"&&self->wl.output_i){
     WlProxy* out=bind(self->wl.output_i,std::min<uint32_t>(version,4));
     auto& info=self->wl_outputs_info[out];info.registry_name=name;
     // wl_output event order: geometry, mode, done, scale, name, description.
     static void (*out_listener[])(void)={
       reinterpret_cast<void(*)(void)>(&Impl::wl_output_geometry),
       reinterpret_cast<void(*)(void)>(&Impl::wl_output_mode),
       reinterpret_cast<void(*)(void)>(&Impl::wl_output_done),
       reinterpret_cast<void(*)(void)>(&Impl::wl_output_scale),
       reinterpret_cast<void(*)(void)>(&Impl::wl_output_name),
       reinterpret_cast<void(*)(void)>(&Impl::wl_output_name)};
     self->wl.proxy_add_listener(out,out_listener,self);
     if(self->wl_xdg_output_mgr)self->wl_attach_xdg_output(out);
   }else if(in=="zxdg_output_manager_v1"&&!self->wl_xdg_output_mgr){
     self->wl_xdg_output_mgr=bind(&self->xdg->xdg_output_mgr,std::min<uint32_t>(version,3));
     for(auto&kv:self->wl_outputs_info)
       if(!kv.second.xdg_output)self->wl_attach_xdg_output(kv.first);
   }else if(in=="wp_fractional_scale_manager_v1"&&!self->wl_frac_mgr){
     self->wl_frac_mgr=bind(&self->xdg->frac_mgr,1);
   }else if(in=="wp_viewporter"&&!self->wl_viewporter){
     self->wl_viewporter=bind(&self->xdg->viewporter,1);
   }else if(in=="zwp_text_input_manager_v3"&&!self->wl_ti_mgr){
     self->wl_ti_mgr=bind(&self->xdg->ti_mgr,1);
     self->wl_ti_maybe_create();
   }else if(in=="xdg_wm_base"&&!self->xdg_wm){
     self->wl_wm_version=std::min<uint32_t>(version,2);
     self->xdg_wm=bind(&self->xdg->wm_base,self->wl_wm_version);
     static void (*wm_listener[])(void)={
       reinterpret_cast<void(*)(void)>(&Impl::wl_wm_ping)};
     self->wl.proxy_add_listener(self->xdg_wm,wm_listener,self);
   }
 }
 void wl_attach_xdg_output(WlProxy* out){
   if(!wl_xdg_output_mgr)return;
   WlProxy* xo=wl.proxy_marshal_flags(wl_xdg_output_mgr,1,&xdg->xdg_output,3,0,nullptr,out);
   if(!xo)return;
   wl_outputs_info[out].xdg_output=xo;wl_xdg_to_output[xo]=out;
   static void (*listener[])(void)={
     reinterpret_cast<void(*)(void)>(&Impl::wl_xdg_output_position),
     reinterpret_cast<void(*)(void)>(&Impl::wl_xdg_output_size),
     reinterpret_cast<void(*)(void)>(&Impl::wl_xdg_output_done),
     reinterpret_cast<void(*)(void)>(&Impl::wl_xdg_output_name),
     reinterpret_cast<void(*)(void)>(&Impl::wl_xdg_output_name)};
   wl.proxy_add_listener(xo,listener,this);
 }
 static void wl_registry_remove(void* data,WlProxy*,uint32_t name){
   auto* self=static_cast<Impl*>(data);
   for(auto it=self->wl_outputs_info.begin();it!=self->wl_outputs_info.end();++it){
     if(it->second.registry_name!=name)continue;
     WlProxy* out=it->first;
     WlProxy* xo=it->second.xdg_output;
     if(xo)self->wl_xdg_to_output.erase(xo);
     self->wl_outputs_info.erase(it);
     // Hot-unplug: destroy the dead proxies so no stale output can be
     // re-applied to a window after the monitor is gone.
     if(xo&&self->wl.proxy_destroy)self->wl.proxy_destroy(xo);
     if(self->wl.proxy_destroy)self->wl.proxy_destroy(out);
     for(auto&kv:self->wins){
       auto&v=kv.second.wl_outputs;
       v.erase(std::remove(v.begin(),v.end(),out),v.end());
       self->wl_apply_entry_output_locked(kv.second);
     }
     self->rebuild_monitor_list_locked();
     break;
   }
 }
 static void wl_output_geometry(void* data,WlProxy* out,int32_t x,int32_t y,int32_t,int32_t,int32_t,const char*,const char*,int32_t){
   auto* self=static_cast<Impl*>(data);auto&i=self->wl_outputs_info[out];
   if(i.mon.width<=0){i.mon.x=x;i.mon.y=y;}
 }
 static void wl_output_mode(void* data,WlProxy* out,uint32_t flags,int32_t w,int32_t h,int32_t){
   auto* self=static_cast<Impl*>(data);auto&i=self->wl_outputs_info[out];
   if(flags&1){i.mode_w=w;i.mode_h=h;} // current mode = physical pixels
 }
 static void wl_output_done(void* data,WlProxy*,...){
   // Scale/mode-only changes (hotplug, resolution switch) arrive here
   // without xdg_output on some compositors: re-apply to windows too.
   auto* self=static_cast<Impl*>(data);self->rebuild_monitor_list_locked();
   for(auto&kv:self->wins)self->wl_apply_entry_output_locked(kv.second);
 }
 static void wl_output_name(void* data,WlProxy* out,const char* name){
   auto* self=static_cast<Impl*>(data);
   if(name&&*name&&self->wl_outputs_info[out].mon.name.empty())
     self->wl_outputs_info[out].mon.name=name;
 }
 static void wl_output_scale(void* data,WlProxy* out,int32_t scale){
   auto* self=static_cast<Impl*>(data);
   if(scale>0)self->wl_outputs_info[out].int_scale=scale;
 }
 static void wl_xdg_output_position(void* data,WlProxy* xo,int32_t x,int32_t y){
   auto* self=static_cast<Impl*>(data);auto it=self->wl_xdg_to_output.find(xo);
   if(it==self->wl_xdg_to_output.end())return;
   auto&m=self->wl_outputs_info[it->second].mon;m.x=x;m.y=y;
 }
 static void wl_xdg_output_size(void* data,WlProxy* xo,int32_t w,int32_t h){
   auto* self=static_cast<Impl*>(data);auto it=self->wl_xdg_to_output.find(xo);
   if(it==self->wl_xdg_to_output.end())return;
   auto&m=self->wl_outputs_info[it->second].mon;m.width=w;m.height=h;
 }
 static void wl_xdg_output_done(void* data,WlProxy*,...){
   auto* self=static_cast<Impl*>(data);self->rebuild_monitor_list_locked();
   for(auto&kv:self->wins)self->wl_apply_entry_output_locked(kv.second);
 }
 static void wl_xdg_output_name(void* data,WlProxy* xo,const char* name){
   auto* self=static_cast<Impl*>(data);auto it=self->wl_xdg_to_output.find(xo);
   if(it==self->wl_xdg_to_output.end()||!name||!*name)return;
   self->wl_outputs_info[it->second].mon.name=name;
 }
 static void wl_fractional_preferred(void* data,WlProxy* frac,uint32_t scale120){
   auto* self=static_cast<Impl*>(data);
   auto it=self->by_fractional.find(frac);if(it==self->by_fractional.end())return;
   auto wi=self->wins.find(it->second);if(wi==self->wins.end())return;
   double host=scale120/120.0;
   if(host<=0)return;
   wi->second.host_scale=host;wi->second.frac_received=true;
   self->wl_apply_entry_output_locked(wi->second);
   wi->second.host_scale=host; // fractional value is authoritative
   self->entry_zoom(wi->second);self->note_detected_scale_locked();
   int w=std::max(1,static_cast<int>(std::lround(wi->second.desc.bounds.width*wi->second.zoom)));
   int h=std::max(1,static_cast<int>(std::lround(wi->second.desc.bounds.height*wi->second.zoom)));
   if(self->host_scaled(wi->second)&&wi->second.client_w>0){
     double fit=self->host_fit_scale(wi->second);
     w=std::max(1,static_cast<int>(std::lround(wi->second.desc.bounds.width*fit)));
     h=std::max(1,static_cast<int>(std::lround(wi->second.desc.bounds.height*fit)));
   }
   if(wi->second.xdg_surface)
     self->wl.proxy_marshal_flags(wi->second.xdg_surface,3,nullptr,self->wl_wm_version,0,0,0,w,h);
   self->wl_present_locked(wi->second);
 }
 static void wl_surface_enter(void* data,WlProxy* surface,WlProxy* out){
   auto* self=static_cast<Impl*>(data);
   auto it=self->by_surface.find(surface);if(it==self->by_surface.end())return;
   auto wi=self->wins.find(it->second);if(wi==self->wins.end())return;
   auto&v=wi->second.wl_outputs;
   v.erase(std::remove(v.begin(),v.end(),out),v.end());v.push_back(out);
   if(!wi->second.frac_received){
     double sc=self->wl_output_scale_of(out);
     if(sc>0)wi->second.host_scale=sc;
   }
   self->wl_apply_entry_output_locked(wi->second);
   self->wl_present_locked(wi->second);
 }
 static void wl_surface_leave(void* data,WlProxy* surface,WlProxy* out){
   auto* self=static_cast<Impl*>(data);
   auto it=self->by_surface.find(surface);if(it==self->by_surface.end())return;
   auto wi=self->wins.find(it->second);if(wi==self->wins.end())return;
   auto&v=wi->second.wl_outputs;
   v.erase(std::remove(v.begin(),v.end(),out),v.end());
   if(!v.empty()&&!wi->second.frac_received){
     double sc=self->wl_output_scale_of(v.back());
     if(sc>0)wi->second.host_scale=sc;
   }
   self->wl_apply_entry_output_locked(wi->second);
 }
 static void wl_wm_ping(void* data,WlProxy* wm,uint32_t serial){
   auto* self=static_cast<Impl*>(data);
   self->wl.proxy_marshal_flags(wm,3,nullptr,self->wl_wm_version,0,serial);
 }
 static void wl_seat_name(void*,WlProxy*,const char*){}
 static void wl_seat_caps(void* data,WlProxy* seat,uint32_t caps){
   auto* self=static_cast<Impl*>(data);
   ++self->phys.wl_seat_capabilities_events;
   self->phys.wl_seat_capabilities=caps;
   if((caps&1)&&!self->wl_pointer){
     self->wl_pointer=self->wl_marshal(seat,0,self->wl.pointer_i,self->wl_seat_version);
     static void (*listener[])(void)={
       reinterpret_cast<void(*)(void)>(&Impl::wl_pointer_enter),
       reinterpret_cast<void(*)(void)>(&Impl::wl_pointer_leave),
       reinterpret_cast<void(*)(void)>(&Impl::wl_pointer_motion),
       reinterpret_cast<void(*)(void)>(&Impl::wl_pointer_button),
       reinterpret_cast<void(*)(void)>(&Impl::wl_pointer_axis),
       reinterpret_cast<void(*)(void)>(&Impl::wl_noop),
       reinterpret_cast<void(*)(void)>(&Impl::wl_noop_u),
       reinterpret_cast<void(*)(void)>(&Impl::wl_noop_uu),
       reinterpret_cast<void(*)(void)>(&Impl::wl_noop_uu),
       reinterpret_cast<void(*)(void)>(&Impl::wl_noop_ui),
       reinterpret_cast<void(*)(void)>(&Impl::wl_noop_uu)};
     self->wl.proxy_add_listener(self->wl_pointer,listener,self);
   }
   if((caps&2)&&!self->wl_keyboard){
     self->wl_keyboard=self->wl_marshal(seat,1,self->wl.keyboard_i,self->wl_seat_version);
     static void (*listener[])(void)={
       reinterpret_cast<void(*)(void)>(&Impl::wl_noop_uui),
       reinterpret_cast<void(*)(void)>(&Impl::wl_keyboard_enter),
       reinterpret_cast<void(*)(void)>(&Impl::wl_keyboard_leave),
       reinterpret_cast<void(*)(void)>(&Impl::wl_keyboard_key),
       reinterpret_cast<void(*)(void)>(&Impl::wl_keyboard_modifiers),
       reinterpret_cast<void(*)(void)>(&Impl::wl_keyboard_repeat_info)};
     self->wl.proxy_add_listener(self->wl_keyboard,listener,self);
   }
 }
 static void wl_noop(void*,WlProxy*){}
 static void wl_noop_u(void*,WlProxy*,uint32_t){}
 static void wl_noop_uu(void*,WlProxy*,uint32_t,uint32_t){}
 static void wl_noop_ui(void*,WlProxy*,uint32_t,int32_t){}
 static void wl_noop_ii(void*,WlProxy*,int32_t,int32_t){}
 static void wl_noop_uui(void*,WlProxy*,uint32_t,uint32_t,int32_t){}
 // Traffic lights (close/minimize/maximize): per-window streams
 // render the title bar without the buttons (measured Tahoe
 // 2026-12-08: blank pill), so the host draws them into the
 // retained frame and intercepts clicks. Centers in guest points.
 static uint32_t traffic_light_action(Entry& e,int lx,int ly,double zoom_x,double zoom_y=0){
   if(e.desc.style_flags&0x20)return 0;
   if(e.desc.bounds.width<120||e.desc.bounds.height<60)return 0;
   if(zoom_y<=0)zoom_y=zoom_x;
   double gx=lx/zoom_x,gy=ly/zoom_y;
   const double centers[3]={20.0,40.0,60.0};
   const uint32_t actions[3]={
     static_cast<uint32_t>(proto::WindowActionKind::Close),
     static_cast<uint32_t>(proto::WindowActionKind::Minimize),
     static_cast<uint32_t>(proto::WindowActionKind::Maximize)};
   for(int i=0;i<3;++i){
     double dx=gx-centers[i],dy=gy-17.0;
     if(dx*dx+dy*dy<=81.0)return actions[i];
   }
   return 0;
 }
 bool send_traffic_light(Entry& e,uint64_t id,int lx,int ly){
   if(!use_wayland()){lx-=host_offset_x(e);ly-=host_offset_y(e);}
   uint32_t action=traffic_light_action(e,lx,ly,entry_zoom_x(e),entry_zoom_y(e));
   if(!action)return false;
   if(action==static_cast<uint32_t>(proto::WindowActionKind::Minimize)){
     minimize_host_locked(e);return true;
   }
   if(!cb.on_window_action)return false;
   // Green button: toggle host fullscreen and resize the guest
   // window to the host monitor aspect (apply_host_fs_state), so
   // the frame fills the monitor with no letterbox and no stretch.
   // Exiting restores the guest window's previous bounds. If the
   // window stays maximized after leaving fullscreen, the following
   // configure re-applies the maximized aspect.
   if(action==static_cast<uint32_t>(proto::WindowActionKind::Maximize)){
     if(use_wayland()&&e.xdg_toplevel){
       if(e.wl_fullscreen){
         apply_host_fs_state(e,id,false,0,0);
         wl.proxy_marshal_flags(e.xdg_toplevel,12,nullptr,wl_wm_version,0);
       }else{
         auto mon=entry_monitor_size(e);
         apply_host_fs_state(e,id,true,mon.first,mon.second);
         wl.proxy_marshal_flags(e.xdg_toplevel,11,nullptr,wl_wm_version,0,nullptr);
       }
       wl.display_flush(wl_dpy);
     }else if(!use_wayland()&&dpy&&e.win&&x.send_event){
       Atom state=x.intern_atom(dpy,"_NET_WM_STATE",0);
       Atom full=x.intern_atom(dpy,"_NET_WM_STATE_FULLSCREEN",0);
       XEvent ev{};ev.type=33; // ClientMessage
       ev.xclient.window=e.win;ev.xclient.message_type=state;
       ev.xclient.format=32;
       // Explicit add/remove: KWin/Xwayland ignored a second toggle.
       ev.xclient.data.l[0]=e.x_fullscreen?0:1;
       if(e.x_fullscreen)apply_host_fs_state(e,id,false,0,0);
       else{auto mon=entry_monitor_size(e);
         apply_host_fs_state(e,id,true,mon.first,mon.second);}
       ev.xclient.data.l[1]=static_cast<long>(full);
       ev.xclient.data.l[2]=0;ev.xclient.data.l[3]=1; // source: application
       x.send_event(dpy,x.root_window(dpy,screen),0,
                    (1L<<19)|(1L<<20),&ev); // SubstructureRedirect|Notify
       x.flush(dpy);
     }
     return true;
   }
   proto::WindowActionEvent ae{};ae.window_id=id;ae.action=action;
   cb.on_window_action(ae);
   return true;
 }
 static void wl_pointer_enter(void* data,WlProxy*,uint32_t serial,WlProxy* surface,
                              int32_t x,int32_t y){
   auto* self=static_cast<Impl*>(data);self->wl_last_serial=serial;
   auto it=self->by_surface.find(surface);
   self->wl_pointer_window=it==self->by_surface.end()?0:it->second;
   self->wl_pointer_x=x/256.0;self->wl_pointer_y=y/256.0;
   ++self->phys.wl_pointer_enter;
   self->note_physical(PK_WL_POINTER_ENTER,self->wl_pointer_window);
   // Sync the guest pointer on enter, like input-test does before a
   // click: a click with no preceding motion otherwise hit-tests at
   // wherever the guest cursor was left.
   auto wi=self->wins.find(self->wl_pointer_window);
   if(wi!=self->wins.end()&&self->cb.on_mouse_move){
     proto::InputMouseMoveEvent me{};me.window_id=self->wl_pointer_window;
     me.x=wi->second.desc.bounds.x+static_cast<int>(
       self->wl_pointer_x/self->entry_zoom_x(wi->second));
     me.y=wi->second.desc.bounds.y+static_cast<int>(
       self->wl_pointer_y/self->entry_zoom_y(wi->second));
     me.modifiers=self->wl_mods;
     self->queue_move_locked(wi->second,me);
   }
 }
 static void wl_pointer_leave(void* data,WlProxy*,uint32_t serial,WlProxy* surface){
   auto* self=static_cast<Impl*>(data);self->wl_last_serial=serial;
   ++self->phys.wl_pointer_leave;
   self->note_physical(PK_WL_POINTER_LEAVE,self->wl_pointer_window);
   // Only clear when the leave is for the surface we think the
   // pointer is on: a leave for the previous surface arriving after
   // enter of the next (focus switch / transient surface) used to
   // zero the current window and drop every following click.
   auto it=self->by_surface.find(surface);
   uint64_t left=it==self->by_surface.end()?0:it->second;
   if(left&&left!=self->wl_pointer_window){
     ++self->phys.wl_leave_stale_ignored;return;
   }
   self->wl_pointer_window=0;
 }
 static void wl_pointer_motion(void* data,WlProxy*,uint32_t,int32_t x,int32_t y){
   auto* self=static_cast<Impl*>(data);
   ++self->phys.wl_pointer_motion;
   self->note_physical(PK_WL_POINTER_MOTION,self->wl_pointer_window);
   self->wl_pointer_x=x/256.0;self->wl_pointer_y=y/256.0;
   if(!self->wl_pointer_window||!self->cb.on_mouse_move)return;
   proto::InputMouseMoveEvent me{};me.window_id=self->wl_pointer_window;
   auto wi=self->wins.find(me.window_id);
   int ox=wi==self->wins.end()?0:wi->second.desc.bounds.x;
   int oy=wi==self->wins.end()?0:wi->second.desc.bounds.y;
   double zoom_x=wi==self->wins.end()?1.0:self->entry_zoom_x(wi->second);
   double zoom_y=wi==self->wins.end()?1.0:self->entry_zoom_y(wi->second);
   me.x=ox+static_cast<int>(self->wl_pointer_x/zoom_x);
   me.y=oy+static_cast<int>(self->wl_pointer_y/zoom_y);
   me.modifiers=self->wl_mods;
   if(wi!=self->wins.end())self->queue_move_locked(wi->second,me);
   else self->cb.on_mouse_move(me);
 }
 static void wl_pointer_button(void* data,WlProxy*,uint32_t serial,uint32_t,
                               uint32_t button,uint32_t state){
   auto* self=static_cast<Impl*>(data);self->wl_last_serial=serial;
   ++self->phys.wl_pointer_button;
   self->note_physical(PK_WL_POINTER_BUTTON,self->wl_pointer_window);
   uint64_t id=self->wl_pointer_window;
   if(!id){++self->phys.wl_button_dropped_no_window;return;}
   auto wi=self->wins.find(id);
   if(wi==self->wins.end()){++self->phys.wl_button_dropped_no_window;return;}
   Entry& e=wi->second;
   if(state==1)e.consumed_press_button=0;
   int lx=static_cast<int>(self->wl_pointer_x),ly=static_cast<int>(self->wl_pointer_y);
   int w=e.client_w>0?e.client_w:e.desc.bounds.width;
   int h=e.client_h>0?e.client_h:e.desc.bounds.height;
   if(state==0&&e.consumed_press_button==button){
     e.consumed_press_button=0;
     ++self->phys.wl_button_release_swallowed;return;
   }
   if(state==1&&button==0x110&&self->send_traffic_light(e,id,lx,ly)){
     e.consumed_press_button=button;
     ++self->phys.wl_button_consumed_traffic_light;return;
   }
   if(state==1&&button==0x110&&e.xdg_toplevel&&self->wl_seat&&!(e.desc.style_flags&0x20)){
     // Host move/resize through xdg-shell: title-bar drag (past the macOS
     // traffic lights) moves; a 6px border resizes. Other presses go to
     // the guest as normal input.
     uint32_t edge=0;
     if(ly<6)edge|=1; if(ly>h-7)edge|=2; if(lx<6)edge|=4; if(lx>w-7)edge|=8;
     if(edge){
       e.consumed_press_button=button;
       ++self->phys.wl_button_consumed_move_resize;
       self->wl.proxy_marshal_flags(e.xdg_toplevel,6,nullptr,self->wl_wm_version,0,
                                    self->wl_seat,serial,edge);
       self->wl.display_flush(self->wl_dpy);return;
     }
     double zoom_x=self->entry_zoom_x(e),zoom_y=self->entry_zoom_y(e);
     if(ly<34*zoom_y&&lx>84*zoom_x&&lx<w-10){
       e.consumed_press_button=button;
       ++self->phys.wl_button_consumed_move_resize;
       self->wl.proxy_marshal_flags(e.xdg_toplevel,5,nullptr,self->wl_wm_version,0,
                                    self->wl_seat,serial);
       self->wl.display_flush(self->wl_dpy);return;
     }
   }
   if(state==1)self->wl_ti_update_cursor_locked(lx,ly);
   if(!self->cb.on_mouse_button)return;
   self->flush_move_locked(e);
   proto::InputMouseButtonEvent be{};be.window_id=id;
   be.x=e.desc.bounds.x+static_cast<int>(lx/self->entry_zoom_x(e));
   be.y=e.desc.bounds.y+static_cast<int>(ly/self->entry_zoom_y(e));
   be.button=button==0x110?0:(button==0x111?1:(button==0x112?2:0));
   be.pressed=state==1;be.modifiers=self->wl_mods;
   be.clicks=be.pressed?self->click_count_locked(e,be.button,lx,ly)
                       :self->release_click_count_locked(e,be.button);
   ++self->phys.wl_button_forwarded;
   self->cb.on_mouse_button(be);
 }
 static void wl_pointer_axis(void* data,WlProxy*,uint32_t,uint32_t axis,int32_t value){
   auto* self=static_cast<Impl*>(data);
   ++self->phys.wl_pointer_axis;
   self->note_physical(PK_WL_POINTER_AXIS,self->wl_pointer_window);
   if(!self->wl_pointer_window||!self->cb.on_scroll)return;
   proto::InputScrollEvent se{};se.window_id=self->wl_pointer_window;
   auto wi=self->wins.find(se.window_id);
   int ox=wi==self->wins.end()?0:wi->second.desc.bounds.x;
   int oy=wi==self->wins.end()?0:wi->second.desc.bounds.y;
   double zoom_x=wi==self->wins.end()?1.0:self->entry_zoom_x(wi->second);
   double zoom_y=wi==self->wins.end()?1.0:self->entry_zoom_y(wi->second);
   se.x=ox+static_cast<int>(self->wl_pointer_x/zoom_x);
   se.y=oy+static_cast<int>(self->wl_pointer_y/zoom_y);
   double delta=-(value/256.0)/10.0;
   if(axis==0)se.delta_y=static_cast<float>(delta);
   else se.delta_x=static_cast<float>(delta);
   se.modifiers=self->wl_mods;
   if(wi!=self->wins.end())self->flush_move_locked(wi->second);
   self->cb.on_scroll(se);
 }
 static void wl_keyboard_enter(void* data,WlProxy*,uint32_t serial,WlProxy* surface,WlArray*){
   auto* self=static_cast<Impl*>(data);self->wl_last_serial=serial;
   auto it=self->by_surface.find(surface);
   self->wl_keyboard_window=it==self->by_surface.end()?0:it->second;
   ++self->phys.wl_keyboard_enter;
   self->note_physical(PK_WL_KEYBOARD_ENTER,self->wl_keyboard_window);
   // Fresh focus: a composition left over from the previous surface
   // must not swallow keys here (see wl_keyboard_leave).
   self->wl_ti_preedit_text.clear();
   self->wl_ti_pending_commit.clear();
   // Never send Focus to a transient surface: the guest implements
   // focus as a title-bar click, which on a context menu selects an
   // item / closes the menu the instant it appears.
   auto kbi=self->wins.find(self->wl_keyboard_window);
   if(self->wl_keyboard_window&&self->cb.on_window_action&&
      kbi!=self->wins.end()&&!(kbi->second.desc.style_flags&0x20)){
     proto::WindowActionEvent ae{};ae.window_id=self->wl_keyboard_window;
     ae.action=static_cast<uint32_t>(proto::WindowActionKind::Focus);
     self->cb.on_window_action(ae);
   }
   if(self->wl_keyboard_window)self->wl_ti_set_enabled(true);
 }
 static void wl_keyboard_leave(void* data,WlProxy*,uint32_t serial,WlProxy* surface){
   auto* self=static_cast<Impl*>(data);self->wl_last_serial=serial;
   ++self->phys.wl_keyboard_leave;
   self->note_physical(PK_WL_KEYBOARD_LEAVE,self->wl_keyboard_window);
   // Same stale-leave guard as the pointer: leaving the previous
   // surface must not unfocus the surface just entered.
   auto it=self->by_surface.find(surface);
   uint64_t left=it==self->by_surface.end()?0:it->second;
   if(left&&left!=self->wl_keyboard_window){
     ++self->phys.wl_leave_stale_ignored;return;
   }
   if(self->wl_keyboard_window&&self->cb.on_focus_lost)
     self->cb.on_focus_lost(self->wl_keyboard_window);
   self->wl_ti_set_enabled(false);
   // Clear IME composition state with the focus. Previously a
   // preedit left non-empty here survived into the next focus and
   // wl_keyboard_key dropped every physical key as "composing"
   // until some later preedit event happened to clear it.
   self->wl_ti_preedit_text.clear();
   self->wl_ti_pending_commit.clear();
   self->wl_keyboard_window=0;self->wl_held_key=0;
 }
 static void wl_keyboard_key(void* data,WlProxy*,uint32_t serial,uint32_t,
                             uint32_t key,uint32_t state){
   auto* self=static_cast<Impl*>(data);self->wl_last_serial=serial;
   ++self->phys.wl_keyboard_key;
   self->note_physical(PK_WL_KEYBOARD_KEY,self->wl_keyboard_window);
   if(state==0&&self->wl_suppressed_keys.erase(key)){
     ++self->phys.wl_key_release_swallowed;return;
   }
   if(state==1)self->wl_suppressed_keys.erase(key); // stale record
   if(!self->wl_keyboard_window||!self->cb.on_key){
     ++self->phys.wl_key_dropped_no_window;
     if(state==1)self->wl_suppressed_keys.insert(key);
     return;
   }
   // Host IME composing: keys belong to the IME (commit arrives via
   // text-input). Forwarding them too double-types romaji in guest.
   if(!self->wl_ti_preedit_text.empty()){
     ++self->phys.wl_key_dropped_preedit;
     if(state==1)self->wl_suppressed_keys.insert(key);
     return;
   }
   auto wi=self->wins.find(self->wl_keyboard_window);
   if(wi!=self->wins.end())self->flush_move_locked(wi->second);
   proto::InputKeyEvent ke{};ke.window_id=self->wl_keyboard_window;
   ke.vk_code=evdev_to_vk(key);ke.mac_keycode=vk_to_mac_keycode(ke.vk_code);
   if(ke.vk_code==0){ // unmapped physical key: guest would see mac 255
     ++self->phys.wl_key_dropped_unmapped;
     if(state==1)self->wl_suppressed_keys.insert(key);
     return;
   }
   ke.modifiers=self->wl_mods;ke.pressed=state==1;
   if(ke.pressed){self->wl_held_key=key;
     self->wl_held_since=std::chrono::steady_clock::now();
     self->wl_repeat_at=self->wl_held_since+
       std::chrono::milliseconds(self->wl_repeat_delay>0?self->wl_repeat_delay:500);}
   else if(self->wl_held_key==key)self->wl_held_key=0;
   ++self->phys.wl_key_forwarded;
   self->cb.on_key(ke);
 }
 static void wl_keyboard_repeat_info(void* data,WlProxy*,int32_t rate,int32_t delay){
   auto* self=static_cast<Impl*>(data);
   self->wl_repeat_rate=rate;self->wl_repeat_delay=delay;
 }
 static void wl_keyboard_modifiers(void* data,WlProxy*,uint32_t serial,
                                   uint32_t depressed,uint32_t,uint32_t,uint32_t){
   auto* self=static_cast<Impl*>(data);self->wl_last_serial=serial;
   ++self->phys.wl_keyboard_modifiers;
   uint32_t m=0;
   if(depressed&1)m|=1;        // Shift
   if(depressed&4)m|=2;        // Control
   if(depressed&8)m|=4;        // Alt (Mod1)
   if(depressed&64)m|=8;       // Super (Mod4) -> Cmd
   self->wl_mods=m;
 }
 static void wl_xdg_surface_configure(void* data,WlProxy* xs,uint32_t serial){
   auto* self=static_cast<Impl*>(data);
   self->wl.proxy_marshal_flags(xs,4,nullptr,self->wl_wm_version,0,serial);
   auto it=self->by_xdg_surface.find(xs);if(it==self->by_xdg_surface.end())return;
   auto wi=self->wins.find(it->second);if(wi==self->wins.end())return;
   wi->second.wl_configured=true;
   self->wl_present_locked(wi->second);
 }
 static void wl_toplevel_configure(void* data,WlProxy* tl,int32_t w,int32_t h,WlArray* states){
   auto* self=static_cast<Impl*>(data);
   auto it=self->by_toplevel.find(tl);if(it==self->by_toplevel.end())return;
   auto wi=self->wins.find(it->second);if(wi==self->wins.end())return;
   Entry& e=wi->second;
   if(w>0&&h>0){e.client_w=w;e.client_h=h;
     if(!e.host_placed){e.host_placed=true;e.requested_w=w;e.requested_h=h;}}
   bool activated=false,maximized=false,fullscreen=false;
   if(states&&states->data){
     auto* arr=static_cast<uint32_t*>(states->data);
     for(size_t i=0;i<states->size/sizeof(uint32_t);++i){
       if(arr[i]==1)maximized=true;   // xdg_toplevel.state.maximized
       if(arr[i]==2)fullscreen=true;  // xdg_toplevel.state.fullscreen
       if(arr[i]==4)activated=true;   // xdg_toplevel.state.activated
     }
   }
   if((e.wl_maximized||e.wl_fullscreen)&&!maximized&&!fullscreen)
     e.host_sized=false; // back to normal: guest size drives again
   e.wl_maximized=maximized;e.wl_fullscreen=fullscreen;
   if(maximized||fullscreen)e.host_sized=true;
   // Host-driven maximize/fullscreen (KWin shortcut, taskbar) gets
   // the same guest-aspect resize as the green button; leaving both
   // restores the guest bounds. Client size is the exact aspect.
   self->apply_host_fs_state(e,it->second,maximized||fullscreen,
     w>0?w:e.client_w,h>0?h:e.client_h);
   if(activated)self->note_host_restored_locked(e,it->second);
   if(activated&&!e.wl_activated&&self->cb.on_window_action&&
      !(e.desc.style_flags&0x20)){
     proto::WindowActionEvent ae{};ae.window_id=it->second;
     ae.action=static_cast<uint32_t>(proto::WindowActionKind::Focus);
     self->cb.on_window_action(ae);
   }
   e.wl_activated=activated;
 }
 static void wl_toplevel_close(void* data,WlProxy* tl){
   auto* self=static_cast<Impl*>(data);
   auto it=self->by_toplevel.find(tl);if(it==self->by_toplevel.end())return;
   if(self->cb.on_window_action){
     proto::WindowActionEvent ae{};ae.window_id=it->second;
     ae.action=static_cast<uint32_t>(proto::WindowActionKind::Close);
     self->cb.on_window_action(ae);
   }
   if(self->wl_keyboard_window)self->wl_ti_set_enabled(true);
 }
 static void wl_buffer_release(void* data,WlProxy* buffer){
   auto* self=static_cast<Impl*>(data);
   auto it=self->wl_buffers.find(buffer);
   if(it!=self->wl_buffers.end()){
     auto wi=self->wins.find(it->second.id);
     if(wi!=self->wins.end()&&wi->second.wl_bufs[it->second.idx].buffer==buffer)
       wi->second.wl_bufs[it->second.idx].busy=false;
   }
 }
 bool wl_start(std::string& err){
   if(!wl.load(err))return false;
   xdg=std::make_unique<XdgInterfaces>(wl);
   const char* name=std::getenv("WAYLAND_DISPLAY");
   wl_dpy=wl.display_connect(name&&*name?name:nullptr);
   if(!wl_dpy){err="wl_display_connect failed (WAYLAND_DISPLAY unavailable)";return false;}
   wl_registry=wl.display_get_registry(wl_dpy);
   static void (*registry_listener[])(void)={
     reinterpret_cast<void(*)(void)>(&Impl::wl_registry_global),
     reinterpret_cast<void(*)(void)>(&Impl::wl_registry_remove)};
   wl.proxy_add_listener(wl_registry,registry_listener,this);
   wl.display_roundtrip(wl_dpy);
   wl.display_roundtrip(wl_dpy);  // seat capabilities arrive after bind
   if(!wl_compositor||!wl_shm||!xdg_wm){
     err="Wayland compositor lacks wl_compositor/wl_shm/xdg_wm_base";
     wl_stop_locked();return false;
   }
   return true;
 }
 void wl_destroy_window_locked(Entry& e){
   // Seat focus must not keep pointing at a destroyed surface: the
   // next physical click/key would be dropped as no-window (or, after
   // recreation, sent before any enter re-established the mapping).
   if(wl_pointer_window&&wl_pointer_window==e.desc.window_id)
     wl_pointer_window=0;
   if(wl_keyboard_window&&wl_keyboard_window==e.desc.window_id){
     wl_keyboard_window=0;wl_held_key=0;
     wl_ti_preedit_text.clear();wl_ti_pending_commit.clear();
   }
   e.consumed_press_button=0;
   if(e.wl_fractional){by_fractional.erase(e.wl_fractional);
     wl.proxy_marshal_flags(e.wl_fractional,0,nullptr,1,1);e.wl_fractional=nullptr;}
   if(e.wl_viewport){
     wl.proxy_marshal_flags(e.wl_viewport,0,nullptr,1,1);e.wl_viewport=nullptr;}
   if(e.xdg_toplevel){by_toplevel.erase(e.xdg_toplevel);
     wl.proxy_marshal_flags(e.xdg_toplevel,0,nullptr,wl_wm_version,1);e.xdg_toplevel=nullptr;}
   if(e.xdg_surface){by_xdg_surface.erase(e.xdg_surface);
     wl.proxy_marshal_flags(e.xdg_surface,0,nullptr,wl_wm_version,1);e.xdg_surface=nullptr;}
   if(e.wl_surface){by_surface.erase(e.wl_surface);
     wl.proxy_marshal_flags(e.wl_surface,0,nullptr,wl_compositor_version,1);e.wl_surface=nullptr;}
   e.wl_configured=false;e.wl_activated=false;e.parented=false;
   for(auto&b:e.wl_bufs){
     if(b.buffer){wl_buffers.erase(b.buffer);
       wl.proxy_marshal_flags(b.buffer,0,nullptr,1,1);}
     if(b.map&&b.map!=MAP_FAILED)::munmap(b.map,b.size);
     if(b.fd>=0)::close(b.fd);
     b=Entry::WlBuf{};
   }
 }
 void wl_stop_locked(){
   // Disconnect destroys every proxy client-side. Marshaling individual
   // destroys here races buffer-release events already queued by the
   // compositor (double-destroy segfault in wl_proxy_marshal_flags), so
   // teardown is disconnect-only; tracked guest windows survive.
   for(auto&kv:wins){
     kv.second.xdg_toplevel=nullptr;kv.second.xdg_surface=nullptr;
     kv.second.wl_fractional=nullptr;kv.second.wl_viewport=nullptr;
     kv.second.wl_outputs.clear();
     kv.second.wl_surface=nullptr;kv.second.wl_configured=false;kv.second.parented=false;
     kv.second.wl_activated=false;
   }
   for(auto&kv:wins)for(auto&b:kv.second.wl_bufs){
     if(b.map&&b.map!=MAP_FAILED)::munmap(b.map,b.size);
     if(b.fd>=0)::close(b.fd);
     b=Entry::WlBuf{};
   }
   wl_buffers.clear();by_surface.clear();by_xdg_surface.clear();by_toplevel.clear();
   by_fractional.clear();wl_outputs_info.clear();wl_xdg_to_output.clear();monitor_list.clear();
   wl_frac_mgr=nullptr;wl_viewporter=nullptr;wl_xdg_output_mgr=nullptr;
   wl_ti_mgr=nullptr;wl_ti=nullptr;ime_active_v=false;
   if(wl_dpy){
     wl.display_flush(wl_dpy);
     wl.display_disconnect(wl_dpy);
   }
   wl_dpy=nullptr;wl_registry=wl_compositor=wl_shm=wl_seat=xdg_wm=nullptr;
   wl_pointer=wl_keyboard=nullptr;wl_pointer_window=wl_keyboard_window=0;
 }
 // Parent child surfaces to their owner so the compositor stacks
 // them above it. Covers transient surfaces (menu/popover/dialog,
 // style 0x20) and layer-0 sheets: an Xcode template sheet is a
 // normal layer-0 window contained in its parent, and without
 // parenting it fell behind the parent host window once the parent
 // capture stopped baking the sheet in (2026-12-08). Enumeration is
 // front-to-back, so the sheet is usually created BEFORE its
 // parent; callers retry on every descriptor update until it sticks.
 bool wl_parent_locked(uint64_t id,Entry& e){
   if(e.parented||!e.xdg_toplevel)return e.parented;
   Entry* parent=nullptr;long parent_area=0;
   for(auto&kv:wins){
     if(kv.first==id||!kv.second.xdg_toplevel)continue;
     if(kv.second.desc.style_flags&0x20)continue;
     if(kv.second.desc.pid!=e.desc.pid)continue;
     auto&b=kv.second.desc.bounds;auto&c=e.desc.bounds;
     if(c.x>=b.x-2&&c.y>=b.y-2&&c.x+c.width<=b.x+b.width+2&&
        c.y+c.height<=b.y+b.height+2&&
        (b.width>b.height?b.width:b.height)>
          (c.width>c.height?c.width:c.height)){
       long area=static_cast<long>(b.width)*b.height;
       if(!parent||area<parent_area){parent=&kv.second;parent_area=area;}
     }
   }
   if(!parent&&(e.desc.style_flags&0x20))
     for(auto&kv:wins)
       if(kv.first!=id&&kv.second.xdg_toplevel&&
          !(kv.second.desc.style_flags&0x20)){parent=&kv.second;break;}
   if(!parent)return false;
   wl.proxy_marshal_flags(e.xdg_toplevel,1,nullptr,wl_wm_version,0,
                          parent->xdg_toplevel);
   e.parented=true;
   return true;
 }
 bool x_parent_locked(uint64_t id,Entry& e){
   if(e.parented||!dpy||!e.win)return e.parented;
   for(auto&kv:wins){
     if(kv.first==id||!kv.second.win)continue;
     if(kv.second.desc.style_flags&0x20)continue;
     if(kv.second.desc.pid!=e.desc.pid)continue;
     auto&b=kv.second.desc.bounds;auto&c=e.desc.bounds;
     if(c.x>=b.x-2&&c.y>=b.y-2&&c.x+c.width<=b.x+b.width+2&&
        c.y+c.height<=b.y+b.height+2){
       Atom transient_for=x.intern_atom(dpy,"WM_TRANSIENT_FOR",0);
       Window owner=kv.second.win;
       x.change_property(dpy,e.win,transient_for,transient_for,32,0,
           reinterpret_cast<const unsigned char*>(&owner),1);
       e.parented=true;
       return true;
     }
   }
   return false;
 }
 bool wl_create_window_locked(uint64_t id,Entry& e,int w,int h){
   e.host_placed=false;
   e.wl_surface=wl_marshal(wl_compositor,0,wl.surface_i,wl_compositor_version);
   if(!e.wl_surface)return false;
   e.xdg_surface=wl.proxy_marshal_flags(xdg_wm,2,&xdg->surface,wl_wm_version,0,
                                        nullptr,e.wl_surface);
   if(!e.xdg_surface){wl_destroy_window_locked(e);return false;}
   static void (*xs_listener[])(void)={
     reinterpret_cast<void(*)(void)>(&Impl::wl_xdg_surface_configure)};
   wl.proxy_add_listener(e.xdg_surface,xs_listener,this);
   e.xdg_toplevel=wl.proxy_marshal_flags(e.xdg_surface,1,&xdg->toplevel,
                                         wl_wm_version,0,nullptr);
   if(!e.xdg_toplevel){wl_destroy_window_locked(e);return false;}
   static void (*tl_listener[])(void)={
     reinterpret_cast<void(*)(void)>(&Impl::wl_toplevel_configure),
     reinterpret_cast<void(*)(void)>(&Impl::wl_toplevel_close)};
   wl.proxy_add_listener(e.xdg_toplevel,tl_listener,this);
   by_surface[e.wl_surface]=id;by_xdg_surface[e.xdg_surface]=id;
   by_toplevel[e.xdg_toplevel]=id;
   {static void (*surf_listener[])(void)={
      reinterpret_cast<void(*)(void)>(&Impl::wl_surface_enter),
      reinterpret_cast<void(*)(void)>(&Impl::wl_surface_leave)};
    wl.proxy_add_listener(e.wl_surface,surf_listener,this);}
   if(wl_frac_mgr){
     e.wl_fractional=wl.proxy_marshal_flags(wl_frac_mgr,1,&xdg->frac,1,0,
                                            nullptr,e.wl_surface);
     if(e.wl_fractional){
       by_fractional[e.wl_fractional]=id;
       static void (*frac_listener[])(void)={
         reinterpret_cast<void(*)(void)>(&Impl::wl_fractional_preferred)};
       wl.proxy_add_listener(e.wl_fractional,frac_listener,this);
     }
   }
   if(wl_viewporter){
     e.wl_viewport=wl.proxy_marshal_flags(wl_viewporter,1,&xdg->viewport,1,0,
                                          nullptr,e.wl_surface);
   }
   wl_parent_locked(id,e);
   e.client_w=w;e.client_h=h;e.client_x=e.desc.bounds.x;e.client_y=e.desc.bounds.y;
   e.requested_x=e.desc.bounds.x;e.requested_y=e.desc.bounds.y;
   e.requested_w=w;e.requested_h=h;e.resize_sent=std::chrono::steady_clock::now();
   std::string title=e.title.empty()?"LSM":e.title;
   wl.proxy_marshal_flags(e.xdg_toplevel,2,nullptr,wl_wm_version,0,title.c_str());
   wl.proxy_marshal_flags(e.xdg_toplevel,3,nullptr,wl_wm_version,0,e.app_id.c_str());
   wl.proxy_marshal_flags(e.xdg_surface,3,nullptr,wl_wm_version,0,0,0,w,h);
   wl.proxy_marshal_flags(e.wl_surface,6,nullptr,wl_compositor_version,0);
   wl.display_flush(wl_dpy);
   return true;
 }
 bool wl_present_locked(Entry& e){
   if(e.host_minimized)return false; // taskbar keeps icon; present on restore
   if(!wl_dpy||!e.wl_surface||!e.wl_configured||e.pixels.empty()||!e.pw||!e.ph)return false;
   size_t size=static_cast<size_t>(e.stride)*e.ph;
   // Pick a free reusable buffer (double buffering); if both are still
   // held by the compositor, drop this frame instead of allocating.
   int idx=-1;
   for(int i=0;i<3;++i){int c=(e.wl_buf_next+i)%3;
     if(!e.wl_bufs[c].busy){idx=c;break;}}
   if(idx<0){
     // Retained frame advanced while all buffers are compositor-held.
     // Mark buffers fully pending or the next reuse copies only a
     // later dirty span and stale/repeated rows remain on screen.
     // Counted: this drop used to be invisible in presented/rejected.
     ++wl_buffer_busy_drops_v;
     for(auto&b:e.wl_bufs)if(b.buffer){b.pend_y=0;b.pend_h=e.ph;b.pend_valid=true;}
     return false;
   }
   e.wl_buf_next=(idx+1)%3;
   auto&b=e.wl_bufs[idx];
   if(b.buffer&&(b.pw!=e.pw||b.ph!=e.ph||b.stride!=e.stride)){
     wl_buffers.erase(b.buffer);
     wl.proxy_marshal_flags(b.buffer,0,nullptr,1,1);
     if(b.map&&b.map!=MAP_FAILED)::munmap(b.map,b.size);
     if(b.fd>=0)::close(b.fd);
     b=Entry::WlBuf{};
   }
   if(!b.buffer){
     b.fd=::memfd_create("lsm-wayland-frame",MFD_CLOEXEC);
     if(b.fd<0)return false;
     if(::ftruncate(b.fd,static_cast<off_t>(size))!=0){::close(b.fd);b.fd=-1;return false;}
     b.map=::mmap(nullptr,size,PROT_READ|PROT_WRITE,MAP_SHARED,b.fd,0);
     if(b.map==MAP_FAILED){::close(b.fd);b.fd=-1;b.map=nullptr;return false;}
     b.size=size;
     WlProxy* pool=wl.proxy_marshal_flags(wl_shm,0,wl.shm_pool_i,1,0,nullptr,b.fd,
                                          static_cast<int32_t>(size));
     if(!pool)return false;
     // ARGB8888 = 0: guest BGRA bytes map directly and alpha is
     // honoured, so the macOS rounded corners/shadow show instead of
     // a square opaque edge (XRGB ignored alpha).
     b.buffer=wl.proxy_marshal_flags(pool,0,wl.buffer_i,1,0,nullptr,0,
         static_cast<int32_t>(e.pw),static_cast<int32_t>(e.ph),
         static_cast<int32_t>(e.stride),0u);
     wl.proxy_marshal_flags(pool,1,nullptr,1,1);
     if(!b.buffer)return false;
     b.pw=e.pw;b.ph=e.ph;b.stride=e.stride;
     b.pend_y=0;b.pend_h=e.ph;b.pend_valid=true; // fresh: copy all rows
     static void (*buffer_listener[])(void)={
       reinterpret_cast<void(*)(void)>(&Impl::wl_buffer_release)};
     wl.proxy_add_listener(b.buffer,buffer_listener,this);
     wl_buffers[b.buffer]={e.desc.window_id,idx};
   }
   {
     // Copy only rows changed since this buffer was last presented
     // (union of this frame's dirty span and spans presented into the
     // other buffer meanwhile); full copy only for a fresh buffer.
     uint32_t dy=std::min(e.last_dirty_y,e.ph);
     uint32_t dh=e.last_dirty_h?std::min(e.last_dirty_h,e.ph-dy):e.ph;
     uint32_t y0=dy,y1=dy+dh;
     if(b.pend_valid){
       y0=std::min(y0,b.pend_y);
       y1=std::max(y1,std::min(e.ph,b.pend_y+b.pend_h));
     }
     // Flat span copy + alpha scan when rows are tightly packed
     // (guest stride is always pw*4): one memcpy for the union span
     // and a 4-pixel SWAR alpha test, instead of per-row memcpy and
     // a 2-pixel scan restarting every row.
     // ARGB8888 is premultiplied; guest pixels are not guaranteed
     // to be. Scale RGB where alpha<255 (corners/shadow) so no
     // bright fringe remains around the rounded window edge.
     auto premultiply=[&](uint8_t* dst,size_t pixels){
       size_t xx=0;
       for(;xx+3<pixels;xx+=4){
         uint64_t w0,w1;
         std::memcpy(&w0,dst+xx*4,8);
         std::memcpy(&w1,dst+xx*4+8,8);
         if(((w0&w1)&0xFF000000FF000000ull)==0xFF000000FF000000ull)
           continue;
         for(size_t k=0;k<4;++k){
           uint8_t a=dst[(xx+k)*4+3];
           if(a!=255){
             dst[(xx+k)*4+0]=static_cast<uint8_t>(dst[(xx+k)*4+0]*a/255);
             dst[(xx+k)*4+1]=static_cast<uint8_t>(dst[(xx+k)*4+1]*a/255);
             dst[(xx+k)*4+2]=static_cast<uint8_t>(dst[(xx+k)*4+2]*a/255);
           }
         }
       }
       for(;xx<pixels;++xx){
         uint8_t a=dst[xx*4+3];
         if(a!=255){
           dst[xx*4+0]=static_cast<uint8_t>(dst[xx*4+0]*a/255);
           dst[xx*4+1]=static_cast<uint8_t>(dst[xx*4+1]*a/255);
           dst[xx*4+2]=static_cast<uint8_t>(dst[xx*4+2]*a/255);
         }
       }
     };
     if(e.stride==e.pw*4){
       uint8_t* dst=static_cast<uint8_t*>(b.map)+
           static_cast<size_t>(y0)*e.stride;
       std::memcpy(dst,e.pixels.data()+static_cast<size_t>(y0)*e.stride,
                   static_cast<size_t>(y1-y0)*e.stride);
       premultiply(dst,static_cast<size_t>(y1-y0)*e.pw);
     }else{
       size_t row_bytes=static_cast<size_t>(e.pw)*4;
       for(uint32_t y=y0;y<y1;++y){
         uint8_t* dst=static_cast<uint8_t*>(b.map)+
             static_cast<size_t>(y)*e.stride;
         std::memcpy(dst,e.pixels.data()+
             static_cast<size_t>(y)*e.stride,row_bytes);
         premultiply(dst,e.pw);
       }
     }
     e.wl_damage_y=y0;e.wl_damage_h=y1-y0;
     b.pend_valid=false;b.pend_h=0;
     // The other buffers now lag by this frame's dirty span.
     for(int oi=0;oi<3;++oi){
       if(oi==idx)continue;
       auto&other=e.wl_bufs[oi];
       if(!other.buffer)continue;
       if(other.pend_valid){
         uint32_t oy0=std::min(other.pend_y,dy);
         uint32_t oy1=std::max(other.pend_y+other.pend_h,dy+dh);
         other.pend_y=oy0;other.pend_h=oy1-oy0;
       }else{other.pend_y=dy;other.pend_h=dh;other.pend_valid=true;}
     }
   }
   b.busy=true;
   entry_zoom(e);
   int logical_w=std::max(1,static_cast<int>(std::lround(e.desc.bounds.width*e.zoom)));
   int logical_h=std::max(1,static_cast<int>(std::lround(e.desc.bounds.height*e.zoom)));
   if(host_scaled(e)&&e.client_w>0&&e.client_h>0){
     double fit=host_fit_scale(e);
     logical_w=std::max(1,static_cast<int>(std::lround(e.desc.bounds.width*fit)));
     logical_h=std::max(1,static_cast<int>(std::lround(e.desc.bounds.height*fit)));
   }
   if(e.xdg_surface)
     wl.proxy_marshal_flags(e.xdg_surface,3,nullptr,wl_wm_version,0,0,0,logical_w,logical_h);
   if(e.wl_viewport){
     // Fractional-scale path: buffer stays at guest density, viewport
     // maps it to the exact logical size for this monitor's scale.
     wl.proxy_marshal_flags(e.wl_viewport,2,nullptr,1,0,logical_w,logical_h);
     if(wl_compositor_version>=3)
       wl.proxy_marshal_flags(e.wl_surface,8,nullptr,wl_compositor_version,0,1);
   }else{
     int scale=std::clamp(static_cast<int>(std::lround(
       static_cast<double>(e.pw)/logical_w)),1,3);
     if(wl_compositor_version>=3)
       wl.proxy_marshal_flags(e.wl_surface,8,nullptr,wl_compositor_version,0,scale);
   }
   wl.proxy_marshal_flags(e.wl_surface,1,nullptr,wl_compositor_version,0,b.buffer,0,0);
   // Damage everything copied into this buffer (dirty union pending
   // rows); damaging only the dirty span left pending rows stale on
   // screen when alternating buffers (black/stale bands).
   uint32_t dy=std::min(e.wl_damage_y,e.ph);
   uint32_t dh=e.wl_damage_h?std::min(e.wl_damage_h,e.ph-dy):e.ph;
   if(wl_compositor_version>=4)
     wl.proxy_marshal_flags(e.wl_surface,9,nullptr,wl_compositor_version,0,
                            0,static_cast<int32_t>(dy),static_cast<int32_t>(e.pw),
                            static_cast<int32_t>(dh));
   else
     wl.proxy_marshal_flags(e.wl_surface,2,nullptr,wl_compositor_version,0,
                            0,0,static_cast<int32_t>(e.pw),static_cast<int32_t>(e.ph));
   wl.proxy_marshal_flags(e.wl_surface,6,nullptr,wl_compositor_version,0);
   wl.display_flush(wl_dpy);
   return true;
 }

 // Minimize the HOST window only: the guest window stays on screen
 // in macOS, so its stream/descriptor survive and the Linux taskbar
 // keeps the app icon; clicking it restores the host window (and
 // un-minimizes the guest when the minimize came from macOS).
 // Sending Minimize to the guest instead made the window vanish
 // from the guest enumeration, the host destroyed the rootless
 // window, and the taskbar icon disappeared with it.
 void minimize_host_locked(Entry& e){
   e.host_minimized=true;
   if(use_wayland()){
     if(e.xdg_toplevel){
       wl.proxy_marshal_flags(e.xdg_toplevel,13,nullptr,wl_wm_version,0);
       wl.display_flush(wl_dpy);
     }
   }else if(dpy&&e.win){
     if(x.iconify_window)x.iconify_window(dpy,e.win,screen);
     else if(x.send_event){
       Atom state=x.intern_atom(dpy,"_NET_WM_STATE",0);
       Atom hidden=x.intern_atom(dpy,"_NET_WM_STATE_HIDDEN",0);
       XEvent ev{};ev.type=33;ev.xclient.window=e.win;
       ev.xclient.message_type=state;ev.xclient.format=32;
       ev.xclient.data.l[0]=1;ev.xclient.data.l[1]=static_cast<long>(hidden);
       ev.xclient.data.l[2]=0;ev.xclient.data.l[3]=1;
       x.send_event(dpy,x.root_window(dpy,screen),0,(1L<<19)|(1L<<20),&ev);
     }
     x.flush(dpy);
   }
 }
 void note_host_restored_locked(Entry& e,uint64_t id){
   if(!e.host_minimized)return;
   e.host_minimized=false;
   if(e.guest_minimized&&cb.on_window_action){
     proto::WindowActionEvent ae{};ae.window_id=id;
     ae.action=static_cast<uint32_t>(proto::WindowActionKind::Restore);
     cb.on_window_action(ae);
   }
   if(use_wayland())wl_present_locked(e);
   else if(dpy&&e.win)draw_locked(e);
 }


 // One-shot Wayland output query, used by the X11 backend under Xwayland
 // where RandR geometry/mm cannot express per-monitor KWin scale (X
 // coordinates use one global scale). Returns logical geometry + scale.
 struct WlMonitorQuery{
   WlApi wl; std::unique_ptr<XdgInterfaces> xdg; WlDisplay* dpy=nullptr;
   WlProxy* mgr=nullptr;
   struct Info{MonitorInfo mon;int mode_w=0;};
   std::unordered_map<WlProxy*,Info> outs;
   std::unordered_map<WlProxy*,WlProxy*> xo2out;
   static void on_global(void* data,WlProxy* reg,uint32_t name,const char* iface,uint32_t version){
     auto* q=static_cast<WlMonitorQuery*>(data);std::string in=iface?iface:"";
     auto bind=[&](const WlInterface* i,uint32_t v)->WlProxy*{
       return q->wl.proxy_marshal_flags(reg,0,i,v,0,name,i->name,v,nullptr);};
     if(in=="wl_output"&&q->wl.output_i){
       WlProxy* out=bind(q->wl.output_i,std::min<uint32_t>(version,4));
       q->outs[out]=Info{};
       static void (*listener[])(void)={
         reinterpret_cast<void(*)(void)>(&WlMonitorQuery::on_geometry),
         reinterpret_cast<void(*)(void)>(&WlMonitorQuery::on_mode),
         reinterpret_cast<void(*)(void)>(&WlMonitorQuery::on_done),
         reinterpret_cast<void(*)(void)>(&WlMonitorQuery::on_scale),
         reinterpret_cast<void(*)(void)>(&WlMonitorQuery::on_name),
         reinterpret_cast<void(*)(void)>(&WlMonitorQuery::on_name)};
       q->wl.proxy_add_listener(out,listener,q);
       if(q->mgr)q->attach(out);
     }else if(in=="zxdg_output_manager_v1"&&!q->mgr){
       q->mgr=bind(&q->xdg->xdg_output_mgr,std::min<uint32_t>(version,3));
       for(auto&kv:q->outs)q->attach(kv.first);
     }
   }
   void attach(WlProxy* out){
     WlProxy* xo=wl.proxy_marshal_flags(mgr,1,&xdg->xdg_output,3,0,nullptr,out);
     if(!xo)return;xo2out[xo]=out;
     static void (*listener[])(void)={
       reinterpret_cast<void(*)(void)>(&WlMonitorQuery::on_pos),
       reinterpret_cast<void(*)(void)>(&WlMonitorQuery::on_size),
       reinterpret_cast<void(*)(void)>(&WlMonitorQuery::on_done),
       reinterpret_cast<void(*)(void)>(&WlMonitorQuery::on_xo_name),
       reinterpret_cast<void(*)(void)>(&WlMonitorQuery::on_xo_name)};
     wl.proxy_add_listener(xo,listener,this);
   }
   static void on_remove(void*,WlProxy*,uint32_t){}
   static void on_geometry(void* d,WlProxy* o,int32_t x,int32_t y,int32_t,int32_t,int32_t,const char*,const char*,int32_t){
     auto*q=static_cast<WlMonitorQuery*>(d);auto&m=q->outs[o].mon;
     if(m.width<=0){m.x=x;m.y=y;}}
   static void on_mode(void* d,WlProxy* o,uint32_t flags,int32_t w,int32_t,int32_t){
     auto*q=static_cast<WlMonitorQuery*>(d);if(flags&1)q->outs[o].mode_w=w;}
   static void on_done(void*,WlProxy*,...){}
   static void on_scale(void* d,WlProxy* o,int32_t scale){
     auto*q=static_cast<WlMonitorQuery*>(d);if(scale>0)q->outs[o].mon.scale=scale;}
   static void on_name(void* d,WlProxy* o,const char* n){
     auto*q=static_cast<WlMonitorQuery*>(d);if(n&&*n)q->outs[o].mon.name=n;}
   static void on_pos(void* d,WlProxy* xo,int32_t x,int32_t y){
     auto*q=static_cast<WlMonitorQuery*>(d);auto it=q->xo2out.find(xo);
     if(it!=q->xo2out.end()){q->outs[it->second].mon.x=x;q->outs[it->second].mon.y=y;}}
   static void on_size(void* d,WlProxy* xo,int32_t w,int32_t h){
     auto*q=static_cast<WlMonitorQuery*>(d);auto it=q->xo2out.find(xo);
     if(it!=q->xo2out.end()){q->outs[it->second].mon.width=w;q->outs[it->second].mon.height=h;}}
   static void on_xo_name(void* d,WlProxy* xo,const char* n){
     auto*q=static_cast<WlMonitorQuery*>(d);auto it=q->xo2out.find(xo);
     if(it!=q->xo2out.end()&&n&&*n)q->outs[it->second].mon.name=n;}
   std::vector<MonitorInfo> run(){
     std::string err;if(!wl.load(err))return {};
     xdg=std::make_unique<XdgInterfaces>(wl);
     const char* name=std::getenv("WAYLAND_DISPLAY");
     dpy=wl.display_connect(name&&*name?name:nullptr);
     if(!dpy)return {};
     WlProxy* reg=wl.display_get_registry(dpy);
     static void (*listener[])(void)={
       reinterpret_cast<void(*)(void)>(&WlMonitorQuery::on_global),
       reinterpret_cast<void(*)(void)>(&WlMonitorQuery::on_remove)};
     wl.proxy_add_listener(reg,listener,this);
     wl.display_roundtrip(dpy);wl.display_roundtrip(dpy);
     std::vector<MonitorInfo> out;
     for(auto&kv:outs){
       MonitorInfo m=kv.second.mon;
       if(m.width>0&&kv.second.mode_w>0)
         m.scale=std::clamp(static_cast<double>(kv.second.mode_w)/m.width,0.5,4.0);
       m.dpi=96.0*m.scale;if(m.name.empty())m.name="display";
       out.push_back(m);
     }
     wl.display_disconnect(dpy);dpy=nullptr;
     std::sort(out.begin(),out.end(),
       [](const MonitorInfo&a,const MonitorInfo&b){return a.x<b.x||(a.x==b.x&&a.y<b.y);});
     if(!out.empty())out[0].primary=true;
     return out;
   }
 };
 void wl_event_loop(){
   while(running){
     {std::lock_guard<std::recursive_mutex> lk(mu);
      for(auto&kv:wins)if(kv.second.move_pending)flush_move_locked(kv.second);
      if(wl_held_key&&wl_keyboard_window&&cb.on_key&&wl_repeat_rate>0&&
         std::chrono::steady_clock::now()>=wl_repeat_at){
        proto::InputKeyEvent ke{};ke.window_id=wl_keyboard_window;
        ke.vk_code=evdev_to_vk(wl_held_key);
        ke.mac_keycode=vk_to_mac_keycode(ke.vk_code);
        ke.modifiers=wl_mods;ke.pressed=1;ke.repeat=1;cb.on_key(ke);
        wl_repeat_at=std::chrono::steady_clock::now()+
          std::chrono::milliseconds(std::max(10,1000/wl_repeat_rate));
      }}
     // Debounced resize sync, mirroring the X11 path. Host position is
     // unknowable on Wayland, so moves are not sent to the guest.
     {std::lock_guard<std::recursive_mutex> lk(mu);
      if(cb.on_window_action){auto now=std::chrono::steady_clock::now();
       for(auto&kv:wins){auto&e=kv.second;
        double base_zoom=entry_zoom(e);
        if(host_scaled(e)){e.requested_w=e.client_w;e.requested_h=e.client_h;}
        else if(e.client_w>0&&e.client_h>0&&(e.client_w!=e.requested_w||e.client_h!=e.requested_h)&&
           (std::abs(e.client_w-e.desc.bounds.width*base_zoom)>2||std::abs(e.client_h-e.desc.bounds.height*base_zoom)>2)&&
           now-e.resize_sent>std::chrono::milliseconds(250)){
         e.requested_w=e.client_w;e.requested_h=e.client_h;e.resize_sent=now;
         proto::WindowActionEvent ae{};ae.window_id=kv.first;
         ae.action=static_cast<uint32_t>(proto::WindowActionKind::Resize);
         double zoom=entry_zoom(e);ae.arg1=static_cast<int>(e.client_w/zoom);ae.arg2=static_cast<int>(e.client_h/zoom);cb.on_window_action(ae);}}}}
     if(!wl_dpy)break;
     while(wl.display_prepare_read(wl_dpy)!=0){
       std::lock_guard<std::recursive_mutex> lk(mu);
       wl.display_dispatch_pending(wl_dpy);
     }
     wl.display_flush(wl_dpy);
     pollfd pfd{wl.display_get_fd(wl_dpy),POLLIN,0};
     int rc=::poll(&pfd,1,8);
     if(rc>0&&(pfd.revents&POLLIN)){
       if(wl.display_read_events(wl_dpy)==0){
         std::lock_guard<std::recursive_mutex> lk(mu);
         wl.display_dispatch_pending(wl_dpy);
       }
     }else{
       wl.display_cancel_read(wl_dpy);
     }
   }
 }

 double x_read_xft_scale_locked(){
   // RESOURCE_MANAGER property is updated by KDE when the scale changes;
   // XGetDefault only sees the database cached at display open.
   if(x.get_window_property&&x.free_mem){
     Atom atom=x.intern_atom(dpy,"RESOURCE_MANAGER",1);
     if(atom){
       Atom actual=0;int fmt=0;unsigned long nitems=0,after=0;unsigned char* prop=nullptr;
       int rc=x.get_window_property(dpy,x.root_window(dpy,screen),atom,0,4096,0,31,
         &actual,&fmt,&nitems,&after,&prop);
       if(rc==0&&prop){
         std::string text(reinterpret_cast<char*>(prop),nitems);
         x.free_mem(prop);
         auto pos=text.find("Xft.dpi:");
         if(pos!=std::string::npos){
           double v=std::atof(text.c_str()+pos+8)/96.0;
           if(v>=0.5&&v<=4)return v;
         }
       }
     }
   }
   if(x.get_default){
     if(char* dpi=x.get_default(dpy,"Xft","dpi")){
       double v=std::atof(dpi)/96.0;
       if(v>=0.5&&v<=4)return v;
     }
   }
   return 0;
 }
 void x_assign_monitors_locked(bool resize_windows){
   for(auto&kv:wins){
     Entry& e=kv.second;
     double zoom=entry_zoom(e);
     // Window rectangle in monitor coordinates: logical under Xwayland
     // (X coords / global scale), X pixels on a plain X server.
     double wx=e.client_x,wy=e.client_y,ww=e.client_w,wh=e.client_h;
     if(x_is_xwayland&&global_x_scale>0){
       wx/=global_x_scale;wy/=global_x_scale;ww/=global_x_scale;wh/=global_x_scale;
     }
     const MonitorInfo* best=nullptr;double best_area=-1;
     for(auto&m:monitor_list){
       double ox=std::max(0.0,std::min(wx+ww,static_cast<double>(m.x+m.width))-std::max(wx,static_cast<double>(m.x)));
       double oy=std::max(0.0,std::min(wy+wh,static_cast<double>(m.y+m.height))-std::max(wy,static_cast<double>(m.y)));
       double area=ox*oy;
       if(area>best_area){best_area=area;best=&m;}
     }
     if(!best)continue;
     bool changed=e.monitor!=best->name||std::abs(e.host_scale-best->scale)>0.01;
     e.monitor=best->name;e.host_scale=best->scale;
     double new_zoom=entry_zoom(e);
     if(changed&&resize_windows&&e.win&&dpy&&std::abs(new_zoom-zoom)>0.01){
       int w=std::max(1,static_cast<int>(std::lround(e.desc.bounds.width*new_zoom)));
       int h=std::max(1,static_cast<int>(std::lround(e.desc.bounds.height*new_zoom)));
       x.move_resize_window(dpy,e.win,e.client_x,e.client_y,
                            static_cast<unsigned>(w),static_cast<unsigned>(h));
       e.client_w=w;e.client_h=h;e.requested_w=w;e.requested_h=h;
       draw_locked(e);
     }
   }
   note_detected_scale_locked();
 }
 void x_poll_monitors_locked(){
   auto now=std::chrono::steady_clock::now();
   if(now<x_poll_at)return;
   x_poll_at=now+std::chrono::milliseconds(500);
   double xft=x_read_xft_scale_locked();
   if(xft>0)global_x_scale=xft;
   std::vector<MonitorInfo> mons;
   if(x_is_xwayland){
     WlMonitorQuery q;
     mons=q.run();
   }
   if(mons.empty()&&xrr.load()){
     int n=0;
     XRRMonitorInfo* arr=xrr.get_monitors(dpy,x.root_window(dpy,screen),1,&n);
     if(arr){
       for(int i=0;i<n;++i){
         MonitorInfo m;m.x=arr[i].x;m.y=arr[i].y;
         m.width=arr[i].width;m.height=arr[i].height;
         m.primary=arr[i].primary!=0;
         double dpi=arr[i].mwidth>0?arr[i].width*25.4/arr[i].mwidth:96.0;
         m.dpi=dpi;m.scale=std::clamp(dpi/96.0,0.5,4.0);
         m.name="display-"+std::to_string(i+1);
         mons.push_back(m);
       }
       xrr.free_monitors(arr);
     }
   }
   if(!mons.empty())monitor_list=mons;
   if(global_x_scale<=0)global_x_scale=1.0;
   x_assign_monitors_locked(true);
 }
 void event_loop(){
   while(running){
     bool any=false;
     {std::lock_guard<std::recursive_mutex> lk(mu);
      x_poll_monitors_locked();
      for(auto&kv:wins)if(kv.second.move_pending)flush_move_locked(kv.second);
      if(cb.on_window_action){auto now=std::chrono::steady_clock::now();
       for(auto&kv:wins){auto&e=kv.second;
        double zoom0=entry_zoom(e);
        if(host_scaled(e)){e.requested_x=e.client_x;e.requested_y=e.client_y;e.requested_w=e.client_w;e.requested_h=e.client_h;}
        else{
        if(e.client_w>0&&(std::abs(e.client_x-e.desc.bounds.x*zoom0)>2||std::abs(e.client_y-e.desc.bounds.y*zoom0)>2)&&
           (e.client_x!=e.requested_x||e.client_y!=e.requested_y)&&
           now-e.move_sent>std::chrono::milliseconds(250)){
         e.requested_x=e.client_x;e.requested_y=e.client_y;e.move_sent=now;
         proto::WindowActionEvent ae{};ae.window_id=kv.first;ae.action=static_cast<uint32_t>(proto::WindowActionKind::Move);
         double zoom=entry_zoom(e);ae.arg1=static_cast<int>(e.client_x/zoom);ae.arg2=static_cast<int>(e.client_y/zoom);cb.on_window_action(ae);}
        if(e.client_w>0&&e.client_h>0&&(e.client_w!=e.requested_w||e.client_h!=e.requested_h)&&
           (std::abs(e.client_w-e.desc.bounds.width*zoom0)>2||std::abs(e.client_h-e.desc.bounds.height*zoom0)>2)&&
           now-e.resize_sent>std::chrono::milliseconds(250)){
         e.requested_w=e.client_w;e.requested_h=e.client_h;e.resize_sent=now;
         proto::WindowActionEvent ae{};ae.window_id=kv.first;ae.action=static_cast<uint32_t>(proto::WindowActionKind::Resize);
         double zoom=entry_zoom(e);ae.arg1=static_cast<int>(e.client_w/zoom);ae.arg2=static_cast<int>(e.client_h/zoom);cb.on_window_action(ae);}}}}
      // Cap events per pass: our own move/resize generates ConfigureNotify
      // events, and draining unboundedly under mu starved every HTTP
      // caller (backend switch appeared to hang the daemon at ~40% CPU).
      int event_budget=64;
      while(dpy&&event_budget-->0&&x.pending(dpy)>0){any=true;XEvent ev{};x.next_event(dpy,&ev);
       if(x.filter_event&&x.filter_event(&ev,0)){
         // IM consumed it. The IM later re-queues a synthetic release
         // for composing keys; forwarding it gave the guest a key-up
         // with no key-down, so remember to drop that release.
         if(ev.type==KeyPress)x_suppressed_releases.insert(ev.xkey.keycode);
         continue;
       }
       Window w=ev.xany.window; auto it=by_win.find(w); if(it==by_win.end())continue; uint64_t id=it->second;
       if(ev.type==Expose){auto wi=wins.find(id);if(wi!=wins.end())draw_locked(wi->second);}
       else if(ev.type==ConfigureNotify){auto wi=wins.find(id);if(wi!=wins.end()&&(wi->second.client_w!=ev.xconfigure.width||wi->second.client_h!=ev.xconfigure.height||wi->second.client_x!=ev.xconfigure.x||wi->second.client_y!=ev.xconfigure.y)){auto&e=wi->second;e.client_w=ev.xconfigure.width;e.client_h=ev.xconfigure.height;e.client_x=ev.xconfigure.x;e.client_y=ev.xconfigure.y;
         // First configure is compositor placement (often on the
         // second monitor), not a user drag: adopt it as requested
         // or the move sync sends the guest window to host coords
         // (x=1820+, mostly off the guest display).
         if(!e.host_placed){e.host_placed=true;e.requested_x=e.client_x;e.requested_y=e.client_y;e.requested_w=e.client_w;e.requested_h=e.client_h;}
         else if(std::abs(e.client_w-e.requested_w)>2||std::abs(e.client_h-e.requested_h)>2)e.host_sized=true;
         if(e.host_sized&&std::abs(e.client_w-e.desc.bounds.width*entry_zoom(e))<=2&&
            std::abs(e.client_h-e.desc.bounds.height*entry_zoom(e))<=2)e.host_sized=false;
         // PropertyNotify can precede the resize: re-apply with the
         // exact client aspect once the configure lands.
         if(e.x_maximized||e.x_fullscreen)
           apply_host_fs_state(e,id,true,e.client_w,e.client_h);
         x_assign_monitors_locked(true);draw_locked(e);}}
       else if(ev.type==KeyPress&&cb.on_input_text&&[&]{auto wi=wins.find(id);return wi!=wins.end()&&wi->second.xic!=nullptr;}()){
         ++phys.x11_key;note_physical(PK_X11_KEY,id);
         auto wi=wins.find(id);char buf[256];KeySym ks=0;int status=0;
         int n=x.utf8_lookup_string(wi->second.xic,&ev.xkey,buf,sizeof(buf)-1,&ks,&status);
         // XLookupChars=2, XLookupBoth=4: committed text from the IM.
         // Plain ASCII single chars keep the key path (shortcuts etc.).
         if(n>0&&(status==2||status==4)){
           buf[n]=0;bool ascii=n==1&&static_cast<unsigned char>(buf[0])<0x80;
           if(!ascii){x_suppressed_releases.insert(ev.xkey.keycode);
             ++phys.x11_text_commit_forwarded;
             note_physical(PK_X11_TEXT_COMMIT,id);
             cb.on_input_text(id,std::string(buf,n));continue;}
         }
         proto::InputKeyEvent ke{};ke.window_id=id;ke.vk_code=keysym_to_vk(x.lookup_keysym(&ev.xkey,0));ke.mac_keycode=vk_to_mac_keycode(ke.vk_code);
         if(ke.vk_code==0){x_suppressed_releases.insert(ev.xkey.keycode);
           ++phys.x11_key_dropped_unmapped;continue;}
         x_suppressed_releases.erase(ev.xkey.keycode);
         ke.modifiers=mods(ev.xkey.state);ke.pressed=1;
         ke.repeat=(x_held_keycode==ev.xkey.keycode)?1:0;x_held_keycode=ev.xkey.keycode;
         flush_move_locked(wi->second);
         if(cb.on_key){++phys.x11_key_forwarded;cb.on_key(ke);}
       }
       else if((ev.type==KeyPress||ev.type==KeyRelease)&&cb.on_key){
         ++phys.x11_key;note_physical(PK_X11_KEY,id);
         if(ev.type==KeyRelease&&x_suppressed_releases.erase(ev.xkey.keycode))continue;
         proto::InputKeyEvent ke{};ke.window_id=id;ke.vk_code=keysym_to_vk(x.lookup_keysym(&ev.xkey,0));ke.mac_keycode=vk_to_mac_keycode(ke.vk_code);
         if(ke.vk_code==0){++phys.x11_key_dropped_unmapped;
           if(ev.type==KeyPress)x_suppressed_releases.insert(ev.xkey.keycode);
           continue;}
         if(ev.type==KeyPress)x_suppressed_releases.erase(ev.xkey.keycode);
         ke.modifiers=mods(ev.xkey.state);ke.pressed=ev.type==KeyPress;
         ke.repeat=(ke.pressed&&x_held_keycode==ev.xkey.keycode)?1:0;
         if(ke.pressed)x_held_keycode=ev.xkey.keycode;
         else if(x_held_keycode==ev.xkey.keycode)x_held_keycode=0;
         {auto wi=wins.find(id);if(wi!=wins.end())flush_move_locked(wi->second);}
         ++phys.x11_key_forwarded;cb.on_key(ke);
       } else if(ev.type==MotionNotify&&cb.on_mouse_move){
         ++phys.x11_motion;note_physical(PK_X11_MOTION,id);
         proto::InputMouseMoveEvent me{};me.window_id=id;{auto wi=wins.find(id);int ox=wi==wins.end()?0:wi->second.desc.bounds.x;int oy=wi==wins.end()?0:wi->second.desc.bounds.y;me.x=ox+static_cast<int>((ev.xmotion.x-(wi==wins.end()?0:host_offset_x(wi->second)))/(wi==wins.end()?1.0:entry_zoom_x(wi->second)));me.y=oy+static_cast<int>((ev.xmotion.y-(wi==wins.end()?0:host_offset_y(wi->second)))/(wi==wins.end()?1.0:entry_zoom_y(wi->second)));}me.modifiers=mods(ev.xmotion.state);
         {auto wi=wins.find(id);if(wi!=wins.end())queue_move_locked(wi->second,me);else cb.on_mouse_move(me);}
       } else if((ev.type==ButtonPress||ev.type==ButtonRelease)){
         unsigned b=ev.xbutton.button;
         ++phys.x11_button;note_physical(PK_X11_BUTTON,id);
         if(ev.type==ButtonPress){auto wi=wins.find(id);
           if(wi!=wins.end())wi->second.consumed_press_button=0;}
         if((b==4||b==5)&&ev.type==ButtonPress&&cb.on_scroll){proto::InputScrollEvent se{};se.window_id=id;{auto wi=wins.find(id);int ox=wi==wins.end()?0:wi->second.desc.bounds.x;int oy=wi==wins.end()?0:wi->second.desc.bounds.y;se.x=ox+static_cast<int>((ev.xbutton.x-(wi==wins.end()?0:host_offset_x(wi->second)))/(wi==wins.end()?1.0:entry_zoom_x(wi->second)));se.y=oy+static_cast<int>((ev.xbutton.y-(wi==wins.end()?0:host_offset_y(wi->second)))/(wi==wins.end()?1.0:entry_zoom_y(wi->second)));}se.delta_y=b==4?1.0f:-1.0f;se.modifiers=mods(ev.xbutton.state);cb.on_scroll(se);}
         else if(ev.type==ButtonRelease&&[&]{auto wi=wins.find(id);
             if(wi!=wins.end()&&wi->second.consumed_press_button==b){
               wi->second.consumed_press_button=0;return true;}
             return false;}()){
           ++phys.x11_button_release_swallowed;}
         else if(b==1&&ev.type==ButtonPress&&[&]{auto wi=wins.find(id);
             if(wi==wins.end()||!send_traffic_light(wi->second,id,ev.xbutton.x,ev.xbutton.y))
               return false;
             wi->second.consumed_press_button=b;return true;}()){
           ++phys.x11_button_consumed_traffic_light;}
         else if(cb.on_mouse_button){proto::InputMouseButtonEvent be{};be.window_id=id;{auto wi=wins.find(id);int ox=wi==wins.end()?0:wi->second.desc.bounds.x;int oy=wi==wins.end()?0:wi->second.desc.bounds.y;be.x=ox+static_cast<int>((ev.xbutton.x-(wi==wins.end()?0:host_offset_x(wi->second)))/(wi==wins.end()?1.0:entry_zoom_x(wi->second)));be.y=oy+static_cast<int>((ev.xbutton.y-(wi==wins.end()?0:host_offset_y(wi->second)))/(wi==wins.end()?1.0:entry_zoom_y(wi->second)));if(wi!=wins.end()){flush_move_locked(wi->second);be.clicks=ev.type==ButtonPress?click_count_locked(wi->second,b==1?0:(b==3?1:2),ev.xbutton.x,ev.xbutton.y):release_click_count_locked(wi->second,b==1?0:(b==3?1:2));}}be.button=b==1?0:(b==3?1:(b==2?2:static_cast<uint8_t>(b)));be.pressed=ev.type==ButtonPress;be.modifiers=mods(ev.xbutton.state);++phys.x11_button_forwarded;cb.on_mouse_button(be);}
       } else if(ev.type==PropertyNotify){
         // _NET_WM_STATE changes: host maximize/fullscreen (KWin
         // shortcut, taskbar, green button) drives the guest-aspect
         // resize, mirroring the Wayland configure states.
         // xproperty.atom is at the same offset as
         // xclient.message_type in the shared XEvent layout here
         // (both follow window).
         auto wi=wins.find(id);
         if(wi!=wins.end()&&
            ev.xclient.message_type==x.intern_atom(dpy,"_NET_WM_STATE",0))
           x_read_wm_state_locked(wi->second,id);
       } else if(ev.type==ClientMessage&&static_cast<Atom>(ev.xclient.data.l[0])==wm_delete&&cb.on_window_action){
         proto::WindowActionEvent ae{};ae.window_id=id;ae.action=static_cast<uint32_t>(proto::WindowActionKind::Close);cb.on_window_action(ae);
       } else if(ev.type==MapNotify){
         auto wi=wins.find(id);if(wi!=wins.end())note_host_restored_locked(wi->second,id);
       } else if(ev.type==FocusIn){
         ++phys.x11_focus_in;note_physical(PK_X11_FOCUS_IN,id);
         {auto wi=wins.find(id);if(wi!=wins.end())note_host_restored_locked(wi->second,id);}
         auto wi=wins.find(id);
         if(wi!=wins.end()&&wi->second.xic&&x.set_ic_focus)x.set_ic_focus(wi->second.xic);
         auto fwi=wins.find(id);
         if(cb.on_window_action&&fwi!=wins.end()&&!(fwi->second.desc.style_flags&0x20)){proto::WindowActionEvent ae{};ae.window_id=id;ae.action=static_cast<uint32_t>(proto::WindowActionKind::Focus);cb.on_window_action(ae);}
       } else if(ev.type==FocusOut){
         ++phys.x11_focus_out;note_physical(PK_X11_FOCUS_OUT,id);
         auto wi=wins.find(id);
         if(wi!=wins.end()&&wi->second.xic&&x.unset_ic_focus)x.unset_ic_focus(wi->second.xic);
         if(cb.on_focus_lost)cb.on_focus_lost(id);
       }
      }
     }
     // Always yield briefly so HTTP/bridge threads can take mu even
     // under a continuous X event stream.
     std::this_thread::sleep_for(std::chrono::milliseconds(any?1:8));
   }
 }
};
RootlessCompositor::RootlessCompositor():impl_(std::make_unique<Impl>()){}
RootlessCompositor::~RootlessCompositor(){stop();}
bool RootlessCompositor::start(InputCallbacks callbacks,std::string& err){
 if(impl_->running)return true;
 if(impl_->pump.joinable())impl_->pump.join();
 impl_->cb=std::move(callbacks);
 impl_->started_pref=impl_->backend_pref;
 impl_->backend_note.clear();
 bool want_wayland=impl_->backend_pref=="wayland"||
   (impl_->backend_pref=="auto"&&std::getenv("WAYLAND_DISPLAY")&&
    *std::getenv("WAYLAND_DISPLAY"));
 if(want_wayland){
   std::string wl_err;
   if(impl_->wl_start(wl_err)){
     impl_->active_backend="wayland";
     impl_->running=true;
     impl_->pump=std::thread([this]{impl_->wl_event_loop();});
     std::vector<std::pair<proto::WindowDescriptor,std::string>> existing;
     {std::lock_guard<std::recursive_mutex> lk(impl_->mu);
      for(auto&kv:impl_->wins)if(!kv.second.wl_surface)existing.push_back({kv.second.desc,kv.second.title});}
     for(auto&item:existing)create_or_update_window(item.first,item.second);
     return true;
   }
   impl_->backend_note="Wayland backend unavailable ("+wl_err+"); fell back to X11/Xwayland";
   err=impl_->backend_note;
 }
 if(!impl_->x.load(err))return false;
 impl_->dpy=impl_->x.open_display(nullptr);
 if(!impl_->dpy){err="XOpenDisplay failed (DISPLAY/Xwayland unavailable)";return false;}
 impl_->active_backend="x11";
 impl_->screen=impl_->x.default_screen(impl_->dpy);
 // Depth-32 ARGB visual so macOS rounded corners/shadow composite
 // instead of a square opaque edge; fall back to the default visual.
 impl_->x_argb_visual=nullptr;impl_->x_argb_depth=0;impl_->x_argb_cmap=0;
 if(impl_->x.match_visual_info&&impl_->x.create_window&&impl_->x.create_colormap){
   struct VisualInfo{Visual* visual;unsigned long visualid;int screen;unsigned depth;
     int c_class;unsigned long red_mask,green_mask,blue_mask;int colormap_size;int bits_per_rgb;};
   VisualInfo vi{};
   if(impl_->x.match_visual_info(impl_->dpy,impl_->screen,32,4 /*TrueColor*/,&vi)&&vi.visual){
     impl_->x_argb_visual=vi.visual;impl_->x_argb_depth=32;
     impl_->x_argb_cmap=impl_->x.create_colormap(impl_->dpy,
         impl_->x.root_window(impl_->dpy,impl_->screen),vi.visual,0 /*AllocNone*/);
   }
 }
 impl_->x_is_xwayland=std::getenv("WAYLAND_DISPLAY")&&*std::getenv("WAYLAND_DISPLAY");
 {std::lock_guard<std::recursive_mutex> lk(impl_->mu);
  double xft=impl_->x_read_xft_scale_locked();
  if(xft>0)impl_->global_x_scale=xft;
  impl_->x_poll_at={};impl_->x_poll_monitors_locked();}
 // Host IME on X11 via XIM (preedit rendered by the IM server,
 // committed text forwarded like Wayland text-input commits).
 if(impl_->x.open_im&&impl_->x.create_ic&&impl_->x.utf8_lookup_string){
   // XIM needs a real locale: without setlocale the C locale makes
   // XOpenIM succeed but composition/commit never deliver (verified
   // against nested KWin+fcitx5: romaji leaked, no commit string).
   std::setlocale(LC_ALL,"");
   if(!impl_->x.supports_locale||impl_->x.supports_locale()){
     const char* mods=std::getenv("XMODIFIERS");
     if(mods&&*mods){
       if(impl_->x.set_locale_modifiers)impl_->x.set_locale_modifiers("");
       impl_->xim=impl_->x.open_im(impl_->dpy,nullptr,nullptr,nullptr);
     }else{
       // Plasma sessions do not export XMODIFIERS; without it XOpenIM
       // opens a dummy IM and host IME silently does nothing. Probe
       // the IM servers a KDE session actually runs.
       for(const char* cand:{"@im=fcitx","@im=ibus"}){
         setenv("XMODIFIERS",cand,1);
         if(impl_->x.set_locale_modifiers)impl_->x.set_locale_modifiers("");
         impl_->xim=impl_->x.open_im(impl_->dpy,nullptr,nullptr,nullptr);
         if(impl_->xim)break;
       }
       if(!impl_->xim)unsetenv("XMODIFIERS");
     }
   }
   if(impl_->xim)impl_->ime_active_v=true;
 }
 impl_->wm_protocols=impl_->x.intern_atom(impl_->dpy,"WM_PROTOCOLS",0);
 impl_->wm_delete=impl_->x.intern_atom(impl_->dpy,"WM_DELETE_WINDOW",0);
 impl_->running=true; impl_->pump=std::thread([this]{impl_->event_loop();});
 // Windows tracked while headless get real host windows now.
 std::vector<std::pair<proto::WindowDescriptor,std::string>> existing;
 {std::lock_guard<std::recursive_mutex> lk(impl_->mu);
  for(auto&kv:impl_->wins)if(!kv.second.win)existing.push_back({kv.second.desc,kv.second.title});}
 for(auto&item:existing)create_or_update_window(item.first,item.second);
 return true;
}
void RootlessCompositor::stop(){
 if(!impl_->running.exchange(false)){return;}
 if(impl_->pump.joinable())impl_->pump.join();
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);
 if(impl_->wl_dpy)impl_->wl_stop_locked();
 if(impl_->dpy){
   for(auto&kv:impl_->wins){
     if(kv.second.xic&&impl_->x.destroy_ic)impl_->x.destroy_ic(kv.second.xic);
     kv.second.xic=nullptr;
     if(kv.second.gc)impl_->x.free_gc(impl_->dpy,kv.second.gc);
     if(kv.second.win)impl_->x.destroy_window(impl_->dpy,kv.second.win);
     kv.second.gc=nullptr;kv.second.win=0;
   }
   impl_->by_win.clear();
   if(impl_->xim&&impl_->x.close_im)impl_->x.close_im(impl_->xim);
   impl_->xim=nullptr;impl_->ime_active_v=false;
   if(impl_->dpy)impl_->x.close_display(impl_->dpy);impl_->dpy=nullptr;
 }
 impl_->active_backend.clear();
 for(auto&kv:impl_->wins){
   auto&e=kv.second;
   e.client_w=e.client_h=e.client_x=e.client_y=0;
   e.requested_w=e.requested_h=e.requested_x=e.requested_y=0;
   e.needs_full_frame=true;e.host_placed=false;
   e.host_sized=false;e.wl_maximized=false;e.wl_fullscreen=false;
   e.x_maximized=false;e.x_fullscreen=false;
   e.fs_guest_applied=false;e.fs_aspect_w=e.fs_aspect_h=0;
   for(auto&b:e.wl_bufs)if(b.buffer){b.pend_y=0;b.pend_h=e.ph;b.pend_valid=true;}
 }
 // Tracked guest windows survive stop(): clear_windows() is the explicit
 // drop, and a backend switch recreates host windows from these entries.
}
void RootlessCompositor::set_backend_pref(const std::string& pref){
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);
 impl_->backend_pref=(pref=="x11"||pref=="wayland")?pref:"auto";
}
std::string RootlessCompositor::backend_pref() const {
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);return impl_->backend_pref;
}
std::string RootlessCompositor::active_backend() const {
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);return impl_->active_backend;
}
std::string RootlessCompositor::started_pref() const {
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);return impl_->started_pref;
}
std::string RootlessCompositor::backend_note() const {
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);return impl_->backend_note;
}
void RootlessCompositor::set_scale_pref(const std::string& pref){
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);
 impl_->scale_pref=(pref=="auto"||std::atof(pref.c_str())>=0.5)?pref:"auto";
}
std::string RootlessCompositor::scale_pref() const {
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);return impl_->scale_pref;
}
double RootlessCompositor::host_scale() const {return impl_->detected_host_scale.load();}
double RootlessCompositor::effective_scale() const {
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);
 double manual=impl_->manual_scale();
 return manual>0?manual:impl_->detected_host_scale.load();
}
double RootlessCompositor::guest_density() const {return impl_->guest_density_v.load();}
uint64_t RootlessCompositor::presented_total() const {return impl_->presented_total_v.load();}
uint64_t RootlessCompositor::present_rejected_total() const {return impl_->present_rejected_v.load();}
uint64_t RootlessCompositor::wl_buffer_busy_drops_total() const {return impl_->wl_buffer_busy_drops_v.load();}
bool RootlessCompositor::ime_active() const {return impl_->ime_active_v.load();}
PhysicalInputStats RootlessCompositor::physical_input_stats() const {
 auto&c=impl_->phys;PhysicalInputStats st;
 st.wl_pointer_enter=c.wl_pointer_enter;st.wl_pointer_leave=c.wl_pointer_leave;
 st.wl_pointer_motion=c.wl_pointer_motion;st.wl_pointer_button=c.wl_pointer_button;
 st.wl_pointer_axis=c.wl_pointer_axis;
 st.wl_keyboard_enter=c.wl_keyboard_enter;st.wl_keyboard_leave=c.wl_keyboard_leave;
 st.wl_keyboard_key=c.wl_keyboard_key;st.wl_keyboard_modifiers=c.wl_keyboard_modifiers;
 st.wl_seat_capabilities_events=c.wl_seat_capabilities_events;
 st.wl_seat_capabilities=c.wl_seat_capabilities;
 st.wl_button_forwarded=c.wl_button_forwarded;
 st.wl_button_consumed_traffic_light=c.wl_button_consumed_traffic_light;
 st.wl_button_consumed_move_resize=c.wl_button_consumed_move_resize;
 st.wl_button_dropped_no_window=c.wl_button_dropped_no_window;
 st.wl_button_release_swallowed=c.wl_button_release_swallowed;
 st.wl_key_forwarded=c.wl_key_forwarded;
 st.wl_key_dropped_no_window=c.wl_key_dropped_no_window;
 st.wl_key_dropped_preedit=c.wl_key_dropped_preedit;
 st.wl_key_dropped_unmapped=c.wl_key_dropped_unmapped;
 st.wl_key_release_swallowed=c.wl_key_release_swallowed;
 st.wl_text_commit_forwarded=c.wl_text_commit_forwarded;
 st.wl_leave_stale_ignored=c.wl_leave_stale_ignored;
 st.x11_button=c.x11_button;st.x11_key=c.x11_key;st.x11_motion=c.x11_motion;
 st.x11_focus_in=c.x11_focus_in;st.x11_focus_out=c.x11_focus_out;
 st.x11_button_forwarded=c.x11_button_forwarded;
 st.x11_key_forwarded=c.x11_key_forwarded;
 st.x11_button_consumed_traffic_light=c.x11_button_consumed_traffic_light;
 st.x11_button_release_swallowed=c.x11_button_release_swallowed;
 st.x11_key_dropped_unmapped=c.x11_key_dropped_unmapped;
 st.x11_text_commit_forwarded=c.x11_text_commit_forwarded;
 st.last_unix_ms=c.last_unix_ms;st.last_window_id=c.last_window_id;
 static const char* kinds[]={"","wl_pointer_enter","wl_pointer_leave",
   "wl_pointer_motion","wl_pointer_button","wl_pointer_axis",
   "wl_keyboard_enter","wl_keyboard_leave","wl_keyboard_key",
   "wl_text_commit","x11_button","x11_key","x11_motion",
   "x11_focus_in","x11_focus_out","x11_text_commit"};
 int k=c.last_kind.load();
 st.last_kind=(k>0&&k<static_cast<int>(sizeof(kinds)/sizeof(kinds[0])))
   ?kinds[k]:"";
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);
 st.wl_pointer_bound=impl_->wl_pointer!=nullptr;
 st.wl_keyboard_bound=impl_->wl_keyboard!=nullptr;
 st.wl_pointer_window=impl_->wl_pointer_window;
 st.wl_keyboard_window=impl_->wl_keyboard_window;
 st.ime_preedit_active=!impl_->wl_ti_preedit_text.empty();
 return st;
}
void RootlessCompositor::refresh_windows(){
 if(!impl_->windows_visible.load())return; // Desktop mode: stay hidden
 struct Existing{proto::WindowDescriptor desc;std::string title,identity;};
 std::vector<Existing> existing;
 {std::lock_guard<std::recursive_mutex> lk(impl_->mu);
  for(auto&kv:impl_->wins)existing.push_back({kv.second.desc,kv.second.title,kv.second.identity});}
 for(auto&item:existing)create_or_update_window(item.desc,item.title,item.identity);
}
bool RootlessCompositor::windows_visible() const {
 return impl_->windows_visible.load();
}
void RootlessCompositor::set_windows_visible(bool visible){
 if(impl_->windows_visible.exchange(visible)==visible)return;
 if(!visible){
   // Hide host surfaces only. Tracked guest windows, descriptors and
   // retained frames survive so returning to Window mode re-shows
   // them without waiting for the guest to re-announce anything.
   std::lock_guard<std::recursive_mutex> lk(impl_->mu);
   if(impl_->use_wayland()){
     for(auto&kv:impl_->wins)impl_->wl_destroy_window_locked(kv.second);
     impl_->wl_pointer_window=0;impl_->wl_keyboard_window=0;
     if(impl_->wl_dpy)impl_->wl.display_flush(impl_->wl_dpy);
   }else if(impl_->dpy){
     for(auto&kv:impl_->wins)
       if(kv.second.win)impl_->x.unmap_window(impl_->dpy,kv.second.win);
     impl_->x.flush(impl_->dpy);
   }
   return;
 }
 // Show again: full repaint from retained frames.
 {
   std::lock_guard<std::recursive_mutex> lk(impl_->mu);
   for(auto&kv:impl_->wins){
     auto&e=kv.second;
     e.last_dirty_y=0;e.last_dirty_h=e.ph;
     for(auto&b:e.wl_bufs)if(b.buffer){
       b.pend_y=0;b.pend_h=e.ph;b.pend_valid=true;}
   }
 }
 refresh_windows();
 // Wayland surfaces created above are unconfigured until the
 // compositor answers; their retained frame is presented on the
 // configure path / next guest frame. X11 windows map in
 // create_or_update_window; draw retained frames now.
 if(!impl_->use_wayland()&&impl_->dpy){
   std::lock_guard<std::recursive_mutex> lk(impl_->mu);
   for(auto&kv:impl_->wins){
     auto&e=kv.second;
     if(e.win&&e.desc.visible){
       // refresh_windows() may have taken the unchanged-heartbeat
       // early return, which does not map; map explicitly here.
       impl_->x.map_window(impl_->dpy,e.win);
       impl_->draw_locked(e);
     }
   }
 }
}
bool RootlessCompositor::is_running() const noexcept {return impl_->running.load();}
std::string RootlessCompositor::gpu_adapter_name() const {
 if(impl_->active_backend=="wayland")return "Wayland native (xdg-shell, wl_shm present)";
 return "X11/Xwayland (software XImage present)";
}
bool RootlessCompositor::create_or_update_window(const proto::WindowDescriptor& desc,const std::string& title,const std::string& identity){
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);
 auto& e=impl_->wins[desc.window_id];
 if(!identity.empty())e.identity=identity;
 e.app_id=app_id_for(e.identity);
 bool is_new=impl_->use_wayland()?e.wl_surface==nullptr:e.win==0;
 int old_x=e.desc.bounds.x,old_y=e.desc.bounds.y;
 bool was_focused=e.desc.focused!=0;
 // Only bounds changes clear the retained frame. A scale_factor
 // change alone (host density request) does not change the frame
 // geometry until the guest stream restarts; clearing here made
 // every following dirty span reject forever (black windows).
 bool size_changed=e.desc.bounds.width!=desc.bounds.width||
                   e.desc.bounds.height!=desc.bounds.height;
 double zoom=impl_->entry_zoom(e)*impl_->scale.load();
 int w=std::max(1,static_cast<int>(std::lround(desc.bounds.width*zoom)));int h=std::max(1,static_cast<int>(std::lround(desc.bounds.height*zoom)));
 // Descriptor heartbeat (~every 2-4 s per window) with nothing
 // changed: skip the re-present / move-resize / XInternAtom round
 // trips the full path does under the compositor lock, which
 // stalled frame presents as a periodic hitch. A scale change
 // alters w/h vs requested and still takes the full path, as does
 // any bounds/title/focus/style change.
 if(!is_new&&title==e.title&&
    (identity.empty()||identity==e.identity)&&
    desc.pid==e.desc.pid&&desc.style_flags==e.desc.style_flags&&
    desc.bounds.x==e.desc.bounds.x&&desc.bounds.y==e.desc.bounds.y&&
    desc.bounds.width==e.desc.bounds.width&&
    desc.bounds.height==e.desc.bounds.height&&
    desc.visible==e.desc.visible&&desc.focused==e.desc.focused&&
    desc.scale_factor==e.desc.scale_factor&&
    ((w==e.requested_w&&h==e.requested_h)||impl_->host_scaled(e)))
   return true;
 e.desc=desc;e.title=title;
 if(!desc.visible&&!(desc.style_flags&0x20)){
   // Guest-minimized (Cmd+M / Dock): keep the host window and its
   // taskbar icon, minimized; do not destroy or unmap it.
   e.guest_minimized=true;
   if(impl_->windows_visible.load()&&(e.win||e.xdg_toplevel))
     impl_->minimize_host_locked(e);
 }else if(desc.visible){
   e.guest_minimized=false;
 }
 if(size_changed&&!is_new){
   // Geometry and frame must apply atomically: drop the old frame so
   // neither backend stretches it into the new size. The next guest
   // capture (urgent for focused/transient) repaints at the new size.
   // A dirty-span frame must not be applied to the cleared retained
   // frame: that mixed old/new rows and repeated text vertically.
   e.pixels.clear();e.pw=0;e.ph=0;e.stride=0;e.needs_full_frame=true;
   for(auto&b:e.wl_bufs)if(b.buffer){b.pend_y=0;b.pend_h=0;b.pend_valid=true;}
 }
 if(!impl_->windows_visible.load()){
   // Desktop mode: track the guest window, create no host window.
   return true;
 }
 if(impl_->use_wayland()){
   if(is_new){
     if(!impl_->wl_create_window_locked(desc.window_id,e,w,h)){
       impl_->wins.erase(desc.window_id);return false;
     }
     // A sheet enumerated before its parent could not be parented
     // at creation; retry now that this window exists.
     for(auto&kv:impl_->wins)
       if(kv.first!=desc.window_id)impl_->wl_parent_locked(kv.first,kv.second);
   }else{
     impl_->wl_parent_locked(desc.window_id,e);
     std::string name=title.empty()?"LSM":title;
     impl_->wl.proxy_marshal_flags(e.xdg_toplevel,2,nullptr,impl_->wl_wm_version,0,name.c_str());
     if(impl_->host_scaled(e)&&e.client_w>0&&e.client_h>0){
       // Host maximized/fullscreen: keep the host client size; the
       // guest frame scales to it in wl_present_locked. Resetting
       // client/requested to the guest size here shrank the window
       // back below the monitor on every descriptor update.
       double fit=impl_->host_fit_scale(e);
       int gw=std::max(1,static_cast<int>(std::lround(e.desc.bounds.width*fit)));
       int gh=std::max(1,static_cast<int>(std::lround(e.desc.bounds.height*fit)));
       impl_->wl.proxy_marshal_flags(e.xdg_surface,3,nullptr,impl_->wl_wm_version,0,0,0,gw,gh);
     }else{
       impl_->wl.proxy_marshal_flags(e.xdg_surface,3,nullptr,impl_->wl_wm_version,0,0,0,w,h);
       e.client_w=w;e.client_h=h;e.requested_w=w;e.requested_h=h;
       e.resize_sent=std::chrono::steady_clock::now();
     }
     impl_->wl_present_locked(e);
   }
   impl_->wl.display_flush(impl_->wl_dpy);return true;
 }
 if(is_new){
   if(!impl_->dpy){
     // Headless daemon: still track the summary (Manager /api/windows and
     // frames_presented are the rootless health signal), just no X window.
     // Entries are dropped by clear_windows() on guest disconnect/stop.
     return true;
   }
   int host_x=static_cast<int>(std::lround(desc.bounds.x*zoom));
   int host_y=static_cast<int>(std::lround(desc.bounds.y*zoom));
   e.host_placed=false;
   if(impl_->x_argb_visual){
     // XSetWindowAttributes subset; CWBackPixel|CWBorderPixel|CWColormap.
     struct Attrs{unsigned long background_pixmap,background_pixel,border_pixmap,border_pixel;
       int bit_gravity,win_gravity,backing_store;unsigned long backing_planes,backing_pixel;
       int save_under;long event_mask,do_not_propagate_mask;int override_redirect;
       unsigned long colormap;unsigned long cursor;};
     Attrs at{};at.background_pixel=0;at.border_pixel=0;at.colormap=impl_->x_argb_cmap;
     e.win=impl_->x.create_window(impl_->dpy,impl_->x.root_window(impl_->dpy,impl_->screen),
         host_x,host_y,static_cast<unsigned>(w),static_cast<unsigned>(h),0,
         impl_->x_argb_depth,1 /*InputOutput*/,impl_->x_argb_visual,
         2|8|8192,&at);
   }else
     e.win=impl_->x.create_simple_window(impl_->dpy,impl_->x.root_window(impl_->dpy,impl_->screen),host_x,host_y,static_cast<unsigned>(w),static_cast<unsigned>(h),0,0,0x202020);
   if(!e.win){impl_->wins.erase(desc.window_id);return false;}
   e.gc=impl_->x.create_gc(impl_->dpy,e.win,0,nullptr);
   impl_->x.select_input(impl_->dpy,e.win,KeyPressMask|KeyReleaseMask|ButtonPressMask|ButtonReleaseMask|PointerMotionMask|ExposureMask|StructureNotifyMask|FocusChangeMask|PropertyChangeMask);
   Atom proto_atom=impl_->wm_delete;impl_->x.set_wm_protocols(impl_->dpy,e.win,&proto_atom,1);
   impl_->by_win[e.win]=desc.window_id;e.client_w=w;e.client_h=h;
   e.client_x=host_x;e.client_y=host_y;
   e.requested_x=host_x;e.requested_y=host_y;
   e.requested_w=w;e.requested_h=h;e.resize_sent=std::chrono::steady_clock::now();
   e.move_sent=std::chrono::steady_clock::now();
   impl_->x_assign_monitors_locked(false);
   // No Linux WM decoration: the macOS window keeps its own title bar and
   // traffic lights; move/resize/close happen through guest input on that
   // chrome and the descriptor stream moves this X window to match.
   {
     struct MotifHints{unsigned long flags,functions,decorations;long input_mode;unsigned long status;};
     MotifHints hints{2 /*MWM_HINTS_DECORATIONS*/,0,0 /*no decorations*/,0,0};
     Atom motif=impl_->x.intern_atom(impl_->dpy,"_MOTIF_WM_HINTS",0);
     impl_->x.change_property(impl_->dpy,e.win,motif,motif,32,0,
         reinterpret_cast<const unsigned char*>(&hints),5);
   }
   {
     // Taskbar icon/grouping: WM_CLASS matches the desktop entry's
     // StartupWMClass (lsm-<bundle>), _NET_WM_ICON carries the real
     // app icon (generic LSM icon when none was synced).
     std::string cls=e.app_id;
     std::string wm_class=cls+"\0"+cls+"\0";
     Atom wm_class_atom=impl_->x.intern_atom(impl_->dpy,"WM_CLASS",0);
     Atom string_atom=impl_->x.intern_atom(impl_->dpy,"STRING",0);
     impl_->x.change_property(impl_->dpy,e.win,wm_class_atom,string_atom,8,0,
         reinterpret_cast<const unsigned char*>(wm_class.data()),
         static_cast<int>(wm_class.size()));
     auto icon=png_to_net_wm_icon(icon_path_for(e.app_id));
     if(icon.size()>2){
       Atom net_icon=impl_->x.intern_atom(impl_->dpy,"_NET_WM_ICON",0);
       Atom cardinal=impl_->x.intern_atom(impl_->dpy,"CARDINAL",0);
       impl_->x.change_property(impl_->dpy,e.win,net_icon,cardinal,32,0,
           reinterpret_cast<const unsigned char*>(icon.data()),
           static_cast<int>(icon.size()));
     }
   }
   impl_->x_parent_locked(desc.window_id,e);
   for(auto&kv:impl_->wins)
     if(kv.first!=desc.window_id)impl_->x_parent_locked(kv.first,kv.second);
   if(desc.visible&&!e.host_minimized)impl_->x.map_window(impl_->dpy,e.win);
   // A newly opened app/folder window must come to the front, not open
   // behind the window it was launched from.
   if((desc.focused||(desc.style_flags&0x20))&&impl_->x.raise_window)
     impl_->x.raise_window(impl_->dpy,e.win);
   impl_->x_read_wm_state_locked(e,desc.window_id);
   if(impl_->xim&&!e.xic){
     // XIMPreeditNothing|XIMStatusNothing = 0x0008|0x0400
     e.xic=impl_->x.create_ic(impl_->xim,"inputStyle",static_cast<unsigned long>(0x0008|0x0400),
       "clientWindow",e.win,"focusWindow",e.win,nullptr);
   }
 } else {
   // Guest-initiated move (title-bar drag inside macOS): adopt the new
   // descriptor position as requested/client so the host-move sync loop
   // does not fight it and snap the guest window back.
   int host_x=static_cast<int>(std::lround(desc.bounds.x*zoom));
   int host_y=static_cast<int>(std::lround(desc.bounds.y*zoom));
   if(desc.bounds.x!=old_x||desc.bounds.y!=old_y){
     e.requested_x=host_x;e.requested_y=host_y;
     e.client_x=host_x;e.client_y=host_y;
   }
   bool resize_pending=impl_->host_scaled(e)||
     (e.requested_w>0&&(std::abs(w-e.requested_w)>2||std::abs(h-e.requested_h)>2)&&
      std::chrono::steady_clock::now()-e.resize_sent<std::chrono::seconds(3));
   bool move_pending=((std::abs(host_x-e.requested_x)>2||std::abs(host_y-e.requested_y)>2)&&
                      std::chrono::steady_clock::now()-e.move_sent<std::chrono::seconds(3));
   int target_x=move_pending?e.client_x:host_x;
   int target_y=move_pending?e.client_y:host_y;
   if(e.host_minimized){
     // Descriptor heartbeats must not un-iconify a minimized window.
   }else if(!resize_pending){
     impl_->x.move_resize_window(impl_->dpy,e.win,target_x,target_y,static_cast<unsigned>(w),static_cast<unsigned>(h));
     e.client_w=w;e.client_h=h;e.requested_w=w;e.requested_h=h;
     e.resize_sent=std::chrono::steady_clock::now();
     e.client_x=target_x;e.client_y=target_y;
   }else if(!impl_->host_scaled(e)){
     impl_->x.move_window(impl_->dpy,e.win,target_x,target_y);
     e.client_x=target_x;e.client_y=target_y;
   }
   if(!move_pending){e.requested_x=target_x;e.requested_y=target_y;
     e.move_sent=std::chrono::steady_clock::now();}
   if(desc.visible&&!e.host_minimized)impl_->x.map_window(impl_->dpy,e.win);
   // Descriptor heartbeats (~2 s) and refresh_windows() must not
   // raise every window again: that restacked/duplicated windows
   // over the user's work. Raise only on a focus transition.
   impl_->x_parent_locked(desc.window_id,e);
   if(((desc.focused&&!was_focused))&&!e.host_minimized&&impl_->x.raise_window)
     impl_->x.raise_window(impl_->dpy,e.win);
 }
 {
   // XStoreName is Latin-1 (Japanese titles mojibake); _NET_WM_NAME is UTF-8.
   std::string name=title.empty()?"LSM":title;
   Atom net_name=impl_->x.intern_atom(impl_->dpy,"_NET_WM_NAME",0);
   Atom utf8=impl_->x.intern_atom(impl_->dpy,"UTF8_STRING",0);
   impl_->x.change_property(impl_->dpy,e.win,net_name,utf8,8,0,
       reinterpret_cast<const unsigned char*>(name.data()),
       static_cast<int>(name.size()));
   impl_->x.store_name(impl_->dpy,e.win,name.c_str());
 }
 impl_->x.flush(impl_->dpy);return true;
}
bool RootlessCompositor::destroy_window(uint64_t id){
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);auto it=impl_->wins.find(id);if(it==impl_->wins.end())return false;
 if(impl_->use_wayland()){
   impl_->wl_destroy_window_locked(it->second);
   impl_->wins.erase(it);
   if(impl_->wl_dpy)impl_->wl.display_flush(impl_->wl_dpy);
   return true;
 }
 if(it->second.xic&&impl_->x.destroy_ic)impl_->x.destroy_ic(it->second.xic);
 if(it->second.gc)impl_->x.free_gc(impl_->dpy,it->second.gc);if(it->second.win){impl_->by_win.erase(it->second.win);impl_->x.destroy_window(impl_->dpy,it->second.win);}
 impl_->wins.erase(it);if(impl_->dpy)impl_->x.flush(impl_->dpy);return true;
}
bool RootlessCompositor::present_bgra_frame(uint64_t id,uint32_t w,uint32_t h,uint32_t stride,const uint8_t* pixels,uint32_t dx,uint32_t dy,uint32_t dw,uint32_t dh,bool dirty_payload,bool count_frame,bool defer_present,bool full_frame){
 if(!pixels||w==0||h==0||stride<w*4)return false;
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);auto it=impl_->wins.find(id);
 if(it==impl_->wins.end())return false; // descriptor first; see above
 auto&e=it->second;
 // Atomic geometry: a frame captured for the previous size/density must
 // never be stretched into the new descriptor geometry (resize and
 // monitor-scale switches raced and produced giant stretched windows).
 if(e.desc.bounds.width>0&&e.desc.bounds.height>0){
   double dx=static_cast<double>(w)/e.desc.bounds.width;
   double dy=static_cast<double>(h)/e.desc.bounds.height;
   if(dx<0.4||dx>2.6||dy<0.4||dy>2.6||std::abs(dx-dy)>0.04*std::max(dx,dy)){
     if(count_frame)++impl_->present_rejected_v;
     return false; // stale-geometry frame; next capture matches
   }
 }
 bool full_span=!dirty_payload||(dy==0&&dh>=h);
 // A retained frame at exactly this geometry is a valid base for a
 // dirty span even when needs_full_frame is set (backend switch kept
 // the pixels). Rejecting partials then livelocked: the guest diffs
 // against its previous frame and never resends a full frame, so
 // every frame was rejected while the guest streamed at 27 fps
 // (measured: 575 rejects, presented ~0).
 bool retained_valid=e.pw==w&&e.ph==h&&e.stride==stride&&
   e.pixels.size()==static_cast<size_t>(stride)*h;
 // Banded frames arrive as several present calls; full_frame says
 // the bands together cover every row, so the first band must not
 // be rejected as a partial frame.
 if(e.needs_full_frame&&!full_span&&!full_frame&&!retained_valid){
   if(count_frame)++impl_->present_rejected_v;
   return false;
 }
 if(e.pw!=w||e.ph!=h||e.stride!=stride){
   if(!full_span&&!full_frame){
     // Geometry changed but this is only a dirty span: applying it to
     // a zeroed retained frame leaves the rest stale/blank/repeated.
     // Only poison when there is no retained frame at all: a nominal
     // polling span arriving while a valid stream frame is retained
     // must not block every following stream span.
     if(e.pixels.empty())e.needs_full_frame=true;
     if(count_frame)++impl_->present_rejected_v;
     return false;
   }
   e.pw=w;e.ph=h;e.stride=stride;e.pixels.assign(static_cast<size_t>(stride)*h,0);
   e.drawn_w=e.drawn_h=0;
   for(auto&b:e.wl_bufs)if(b.buffer){b.pend_y=0;b.pend_h=h;b.pend_valid=true;}
 }
 if(full_span||full_frame||retained_valid)e.needs_full_frame=false;
 uint32_t x0=std::min(dx,w),y0=std::min(dy,h);uint32_t cw=dw?std::min(dw,w-x0):w-x0;uint32_t ch=dh?std::min(dh,h-y0):h-y0;
 if(dirty_payload){
   // Payload holds only rows [dy, dy+dh) of the full frame, tightly
   // packed at the retained stride: one memcpy for the whole span.
   std::memcpy(&e.pixels[static_cast<size_t>(y0)*stride],pixels,
               static_cast<size_t>(ch)*stride);
 }else if(dx==0&&dy==0&&cw==w&&ch==h)std::memcpy(e.pixels.data(),pixels,static_cast<size_t>(stride)*h);
 else for(uint32_t y=0;y<ch;++y)std::memcpy(&e.pixels[static_cast<size_t>(y0+y)*stride+x0*4],pixels+static_cast<size_t>(y0+y)*stride+x0*4,static_cast<size_t>(cw)*4);
 // Rounded-corner alpha mask: display-stream crops have alpha=255
 // even in the transparent corner triangles (the desktop behind
 // showed as a square edge/fringe). Clear alpha outside a rounded
 // rect so only the macOS window shape composites. Radius ~12 pt
 // at capture density (menus/popups are tighter).
 {
   double dens=e.desc.bounds.width>0?
     static_cast<double>(w)/e.desc.bounds.width:1.0;
   // Tahoe windows have a larger corner radius than 12pt, and the
   // captured 1px border stroke/shadow just inside the arc showed as
   // a blue fringe. Use 18pt and erode the mask by ~1.5 capture px.
   double rpt=(e.desc.style_flags&0x20)?10.0:18.0;
   int r=static_cast<int>(std::lround(rpt*dens));
   r=std::min(r,std::min(static_cast<int>(w),static_cast<int>(h))/2);
   // Only when the copied span touches the corner rows; a scroll
   // span in the middle leaves the already-masked corners intact.
   // Only the corner rows the copied span actually overwrote need
   // re-masking; a scroll span touching the bottom rows used to
   // re-run the top corners too, every frame.
   bool touch_top=y0<static_cast<uint32_t>(r);
   bool touch_bottom=y0+ch>h-static_cast<uint32_t>(r);
   if(r>2&&(touch_top||touch_bottom)){
     double rr=static_cast<double>(r)-1.5;
     for(int cy=0;cy<r;++cy)for(int cx=0;cx<r;++cx){
       double dx=r-cx-0.5,dy=r-cy-0.5;
       if(dx*dx+dy*dy<=rr*rr)continue;
       auto clear=[&](uint32_t px,uint32_t py){
         if(px<w&&py<h)e.pixels[static_cast<size_t>(py)*stride+px*4+3]=0;};
       if(touch_top){clear(cx,cy);clear(w-1-cx,cy);}
       if(touch_bottom){clear(cx,h-1-cy);clear(w-1-cx,h-1-cy);}
     }
   }
 }
 // Traffic-light overlay (see traffic_light_action): drawn into
 // the retained frame so both backends show the buttons even
 // though per-window capture omits them.
 // Only when the copied span touches the title-bar rows: sparse
 // band presents call this per run, and redrawing the buttons for
 // a mid-window scroll run is wasted sqrt work.
 if(!(e.desc.style_flags&0x20)&&e.desc.bounds.width>=120&&
    e.desc.bounds.height>=60&&y0<static_cast<uint32_t>(32*(e.desc.bounds.width>0?static_cast<double>(w)/e.desc.bounds.width:1.0))){
   double dens=e.desc.bounds.width>0?
     static_cast<double>(w)/e.desc.bounds.width:1.0;
   const uint8_t cols[3][3]={{0x57,0x5f,0xff},{0x2e,0xbc,0xfe},{0x40,0xc8,0x28}}; // BGRA
   double radius=6.0*dens;
   for(int i=0;i<3;++i){
     double cx=(20.0+20.0*i)*dens,cy=17.0*dens;
     int x0=static_cast<int>(cx-radius-1),x1=static_cast<int>(cx+radius+1);
     int y0=static_cast<int>(cy-radius-1),y1=static_cast<int>(cy+radius+1);
     for(int py=y0;py<=y1;++py)for(int px=x0;px<=x1;++px){
       if(px<0||py<0||px>=static_cast<int>(w)||py>=static_cast<int>(h))continue;
       double dx=px+0.5-cx,dy=py+0.5-cy;
       double dist=std::sqrt(dx*dx+dy*dy);
       if(dist>radius)continue;
       uint8_t* dst=&e.pixels[static_cast<size_t>(py)*stride+px*4];
       if(e.desc.focused){dst[0]=cols[i][0];dst[1]=cols[i][1];dst[2]=cols[i][2];}
       else{dst[0]=dst[1]=dst[2]=0xc8;}
       dst[3]=255;
     }
   }
 }
 // Deferred band presents accumulate the dirty union; overwriting
 // with the last band left earlier bands out of the Wayland damage /
 // buffer-pending span and the X11 dirty put.
 if(e.pend_shift_valid){
   uint32_t uy=std::min(e.pend_shift_y,y0);
   uint32_t uy1=std::max(e.pend_shift_y+e.pend_shift_h,y0+(ch?ch:h));
   e.last_dirty_y=uy;e.last_dirty_h=uy1-uy;
   e.pend_shift_valid=false;e.pend_shift_h=0;
 }else if(count_frame||e.last_dirty_h==0){
   e.last_dirty_y=y0;e.last_dirty_h=ch?ch:h;
 }else{
   uint32_t uy=std::min(e.last_dirty_y,y0);
   uint32_t uy1=std::max(e.last_dirty_y+e.last_dirty_h,y0+(ch?ch:h));
   e.last_dirty_y=uy;e.last_dirty_h=uy1-uy;
 }
 // Presented counts on commit success, not on frame arrival:
 // a frame whose Wayland buffers were all compositor-held (or
 // whose window is minimized/hidden) never reached the screen.
 // Banded frames count on the final band (count_frame rides the
 // first band, defer_present the rest).
 if(count_frame&&defer_present)e.pend_present_count=true;
 // Density from normal windows only: a 50px menu pill once skewed
 // guest_density to 0.055 and with it the capture-density request.
 if(e.desc.bounds.width>=200&&!(e.desc.style_flags&0x20))
   impl_->guest_density_v=static_cast<double>(w)/e.desc.bounds.width;
 if(!defer_present){
   bool want_count=(count_frame||e.pend_present_count)&&
       impl_->windows_visible.load()&&!e.host_minimized;
   e.pend_present_count=false;
   if(impl_->windows_visible.load()&&!e.host_minimized){
     bool committed=impl_->use_wayland()?impl_->wl_present_locked(e)
         :impl_->draw_locked(e,e.last_dirty_y,e.last_dirty_h);
     if(committed&&want_count){++e.frames;++impl_->presented_total_v;}
   }
 }
 return true;
}
bool RootlessCompositor::shift_retained_frame(uint64_t id,uint32_t w,uint32_t h,
                                              int32_t dy,uint32_t region_y,
                                              uint32_t region_h){
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);
 auto it=impl_->wins.find(id);
 if(it==impl_->wins.end())return false;
 auto&e=it->second;
 int32_t ady=dy>0?dy:-dy;
 if(dy==0||ady>512||e.pw!=w||e.ph!=h||e.needs_full_frame||
    e.pixels.size()!=static_cast<size_t>(e.stride)*h||
    region_y>=h||region_h==0||region_y+region_h>h||
    region_h<=static_cast<uint32_t>(ady)){
   ++impl_->present_rejected_v;
   return false;
 }
 // Mirror the guest prev-frame shift exactly (content up by dy:
 // rows move to smaller y). Exposed rows keep stale pixels until
 // the band span present that immediately follows overwrites them.
 if(dy>0)
   std::memmove(&e.pixels[static_cast<size_t>(region_y)*e.stride],
       &e.pixels[static_cast<size_t>(region_y+dy)*e.stride],
       static_cast<size_t>(region_h-dy)*e.stride);
 else
   std::memmove(&e.pixels[static_cast<size_t>(region_y-dy)*e.stride],
       &e.pixels[static_cast<size_t>(region_y)*e.stride],
       static_cast<size_t>(region_h+dy)*e.stride);
 e.pend_shift_y=region_y;e.pend_shift_h=region_h;
 e.pend_shift_valid=true;
 return true;
}
RootlessCompositor::PerfMetrics RootlessCompositor::benchmark_present(uint32_t w,uint32_t h,uint32_t frame_count,bool){
 PerfMetrics m{};std::vector<uint8_t> px(static_cast<size_t>(w)*h*4,0x40);std::vector<double> times;
 proto::WindowDescriptor d{};d.window_id=0x57534d;d.bounds.width=static_cast<int>(w);d.bounds.height=static_cast<int>(h);d.visible=1;
 if(!create_or_update_window(d,"LSM benchmark"))return m;
 for(uint32_t i=0;i<frame_count;++i){auto t0=std::chrono::steady_clock::now();present_bgra_frame(d.window_id,w,h,w*4,px.data());auto t1=std::chrono::steady_clock::now();times.push_back(std::chrono::duration<double,std::micro>(t1-t0).count());}
 destroy_window(d.window_id);if(times.empty())return m;std::sort(times.begin(),times.end());
 double sum=0;for(double t:times)sum+=t;m.frames=times.size();m.avg_us=sum/times.size();m.p50_us=times[times.size()/2];m.p99_us=times[std::min(times.size()-1,static_cast<size_t>(times.size()*0.99))];m.fps=m.avg_us>0?1e6/m.avg_us:0;return m;
}
void RootlessCompositor::clear_windows(){
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);
 if(impl_->use_wayland()){
   for(auto&kv:impl_->wins)impl_->wl_destroy_window_locked(kv.second);
   impl_->wins.clear();
   if(impl_->wl_dpy)impl_->wl.display_flush(impl_->wl_dpy);
   return;
 }
 for(auto&kv:impl_->wins){
   if(kv.second.gc&&impl_->dpy)impl_->x.free_gc(impl_->dpy,kv.second.gc);
   if(kv.second.win&&impl_->dpy)impl_->x.destroy_window(impl_->dpy,kv.second.win);
 }
 impl_->wins.clear();impl_->by_win.clear();
 if(impl_->dpy)impl_->x.flush(impl_->dpy);
}
std::vector<WindowSummary> RootlessCompositor::list_windows() const {
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);std::vector<WindowSummary> out;
 for(auto&kv:impl_->wins){auto&e=kv.second;
   WindowSummary w{};w.window_id=kv.first;w.pid=e.desc.pid;w.title=e.title;
   w.x=e.desc.bounds.x;w.y=e.desc.bounds.y;
   w.width=e.desc.bounds.width;w.height=e.desc.bounds.height;
   w.visible=e.desc.visible!=0&&impl_->windows_visible.load();w.focused=e.desc.focused!=0;
   w.frames_presented=e.frames;w.monitor=e.monitor;
   w.host_scale=impl_->entry_host_scale(e);w.zoom=impl_->entry_zoom_x(e);
   w.minimized=e.host_minimized||e.guest_minimized;
   w.frame_width=static_cast<int32_t>(e.pw);w.frame_height=static_cast<int32_t>(e.ph);
   out.push_back(w);}
 return out;
}
std::vector<MonitorInfo> RootlessCompositor::monitors() const {
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);
 return impl_->monitor_list;
}
bool RootlessCompositor::inject_input_for_test(uint64_t id,const std::string& action,
                                               int x,int y,int arg){
 if(!impl_->windows_visible.load())return false; // Desktop mode
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);
 auto it=impl_->wins.find(id);if(it==impl_->wins.end())return false;
 auto& e=it->second;auto& cb=impl_->cb;
 // x/y are window-local macOS points. Reject out-of-window points
 // instead of silently clicking another window or the desktop.
 bool point_action=action=="click"||action=="double-click"||
   action=="right-click"||action=="right-down"||action=="right-up"||
   action=="left-down"||action=="left-up"||action=="scroll";
 if(point_action&&(x<0||y<0||x>=e.desc.bounds.width||y>=e.desc.bounds.height))
   return false;
 int gx=e.desc.bounds.x+x,gy=e.desc.bounds.y+y;
 auto button_event=[&](uint8_t button,uint16_t clicks,uint8_t pressed){
   if(!cb.on_mouse_button)return false;
   proto::InputMouseMoveEvent me{};me.window_id=id;me.x=gx;me.y=gy;
   if(cb.on_mouse_move)cb.on_mouse_move(me);
   proto::InputMouseButtonEvent be{};be.window_id=id;be.x=gx;be.y=gy;
   be.button=button;be.clicks=clicks;be.pressed=pressed;
   cb.on_mouse_button(be);
   return true;
 };
 auto click=[&](uint8_t button,uint16_t clicks){
   // Split down/up actions exist for context menus: AppKit menu
   // tracking can swallow a zero-interval synthetic right-click.
   return button_event(button,clicks,1)&&button_event(button,clicks,0);
 };
 if(action=="click"){
   // Route through send_traffic_light so the green button's host
   // fullscreen toggle is exercised identically to a physical click.
   int lx=static_cast<int>(std::lround(x*impl_->entry_zoom_x(e)));
   int ly=static_cast<int>(std::lround(y*impl_->entry_zoom_y(e)));
   if(!impl_->use_wayland()){lx+=impl_->host_offset_x(e);ly+=impl_->host_offset_y(e);}
   if(impl_->send_traffic_light(e,id,lx,ly))return true;
   return click(0,1);
 }
 if(action=="double-click"){
   // Physical sequence: down/up with click count 1, then down/up
   // with click count 2. A single down/up pair carrying clicks=2
   // opened Finder folders even while real double clicks (whose
   // release carried clicks=1) did not, masking the bug.
   return click(0,1)&&click(0,2);
 }
 if(action=="right-click")return click(1,1);
 if(action=="right-down")return button_event(1,1,1);
 if(action=="right-up")return button_event(1,1,0);
 if(action=="left-down")return button_event(0,1,1);
 if(action=="left-up")return button_event(0,1,0);
 if(action=="key"){
   if(!cb.on_key)return false;
   proto::InputKeyEvent ke{};ke.window_id=id;ke.mac_keycode=static_cast<uint32_t>(arg);
   ke.modifiers=static_cast<uint32_t>(x); // x = modifiers for key action
   ke.pressed=1;cb.on_key(ke);ke.pressed=0;cb.on_key(ke);return true;
 }
 if(action=="scroll"){
   if(!cb.on_scroll)return false;
   proto::InputScrollEvent se{};se.window_id=id;se.x=gx;se.y=gy;
   se.delta_y=static_cast<float>(arg);cb.on_scroll(se);return true;
 }
 if(action=="move-window"||action=="resize"||action=="close"||action=="focus"){
   if(!cb.on_window_action)return false;
   proto::WindowActionEvent ae{};ae.window_id=id;
   ae.action=static_cast<uint32_t>(
     action=="move-window"?proto::WindowActionKind::Move:
     action=="resize"?proto::WindowActionKind::Resize:
     action=="close"?proto::WindowActionKind::Close:
                      proto::WindowActionKind::Focus);
   ae.arg1=x;ae.arg2=y;cb.on_window_action(ae);return true;
 }
 return false;
}
bool RootlessCompositor::set_window_identity(uint64_t id,const std::string&,const std::string&){
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);return impl_->wins.count(id)!=0;
}
void RootlessCompositor::set_ui_scale(float s){impl_->scale=std::clamp(s,0.5f,3.0f);}
float RootlessCompositor::ui_scale() const {return impl_->scale.load();}
void RootlessCompositor::set_frame_density(float d){impl_->density=std::max(0.25f,d);}
bool RootlessCompositor::window_screen_rect(uint64_t id,int& l,int& t,int& r,int& b) const {
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);auto it=impl_->wins.find(id);if(it==impl_->wins.end())return false;
 l=it->second.desc.bounds.x;t=it->second.desc.bounds.y;r=l+it->second.client_w;b=t+it->second.client_h;return true;
}
} // namespace lsm::compositor
