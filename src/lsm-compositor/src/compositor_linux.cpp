#include "lsm/compositor.hpp"
#include "lsm/window_viewport.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <thread>
#include <unordered_map>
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
constexpr long KeyPressMask=1L<<0,KeyReleaseMask=1L<<1,ButtonPressMask=1L<<2,ButtonReleaseMask=1L<<3,PointerMotionMask=1L<<6,ExposureMask=1L<<15,StructureNotifyMask=1L<<17,FocusChangeMask=1L<<21;
constexpr int KeyPress=2,KeyRelease=3,ButtonPress=4,ButtonRelease=5,MotionNotify=6,FocusIn=9,FocusOut=10,Expose=12,ConfigureNotify=22,ClientMessage=33;
constexpr int ZPixmap=2;
struct XApi{
 void* lib=nullptr;
 Display* (*open_display)(const char*)=nullptr; int (*close_display)(Display*)=nullptr;
 int (*default_screen)(Display*)=nullptr; Window (*root_window)(Display*,int)=nullptr;
 int (*default_depth)(Display*,int)=nullptr; Visual* (*default_visual)(Display*,int)=nullptr;
 Window (*create_simple_window)(Display*,Window,int,int,unsigned,unsigned,unsigned,unsigned long,unsigned long)=nullptr;
 int (*select_input)(Display*,Window,long)=nullptr; int (*map_window)(Display*,Window)=nullptr;
 int (*destroy_window)(Display*,Window)=nullptr; int (*store_name)(Display*,Window,const char*)=nullptr;
 int (*move_resize_window)(Display*,Window,int,int,unsigned,unsigned)=nullptr;
 int (*move_window)(Display*,Window,int,int)=nullptr;
 GC (*create_gc)(Display*,Window,unsigned long,void*)=nullptr; int (*free_gc)(Display*,GC)=nullptr;
 XImage* (*create_image)(Display*,Visual*,unsigned,int,int,char*,unsigned,unsigned,int,int)=nullptr;
 int (*put_image)(Display*,Window,GC,XImage*,int,int,int,int,unsigned,unsigned)=nullptr;
 int (*destroy_image)(XImage*)=nullptr; int (*flush)(Display*)=nullptr; int (*pending)(Display*)=nullptr;
 int (*next_event)(Display*,XEvent*)=nullptr; Atom (*intern_atom)(Display*,const char*,int)=nullptr;
 int (*set_wm_protocols)(Display*,Window,Atom*,int)=nullptr; KeySym (*lookup_keysym)(XKeyEvent*,int)=nullptr;
 int (*connection_number)(Display*)=nullptr;
 int (*change_property)(Display*,Window,Atom,Atom,int,int,const unsigned char*,int)=nullptr;
 template<typename T> bool sym(T& fn,const char* n){fn=reinterpret_cast<T>(dlsym(lib,n));return fn!=nullptr;}
 bool load(std::string& err){
   lib=dlopen("libX11.so.6",RTLD_NOW|RTLD_LOCAL); if(!lib){err=dlerror()?dlerror():"libX11.so.6 not found";return false;}
   bool ok=sym(open_display,"XOpenDisplay")&&sym(close_display,"XCloseDisplay")&&sym(default_screen,"XDefaultScreen")
     &&sym(root_window,"XRootWindow")&&sym(default_depth,"XDefaultDepth")&&sym(default_visual,"XDefaultVisual")
     &&sym(create_simple_window,"XCreateSimpleWindow")&&sym(select_input,"XSelectInput")&&sym(map_window,"XMapWindow")
     &&sym(destroy_window,"XDestroyWindow")&&sym(store_name,"XStoreName")&&sym(move_resize_window,"XMoveResizeWindow")&&sym(move_window,"XMoveWindow")
     &&sym(create_gc,"XCreateGC")&&sym(free_gc,"XFreeGC")&&sym(create_image,"XCreateImage")&&sym(put_image,"XPutImage")
     &&sym(destroy_image,"XDestroyImage")&&sym(flush,"XFlush")&&sym(pending,"XPending")&&sym(next_event,"XNextEvent")
     &&sym(intern_atom,"XInternAtom")&&sym(set_wm_protocols,"XSetWMProtocols")&&sym(lookup_keysym,"XLookupKeysym")
     &&sym(connection_number,"XConnectionNumber")&&sym(change_property,"XChangeProperty");
   if(!ok)err="libX11 missing required symbols"; return ok;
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
  case 0xffff:return 0x2e;default:return 0;
 }
}
uint32_t mods(unsigned state){uint32_t m=0;if(state&1)m|=1;if(state&4)m|=2;if(state&8)m|=4;if(state&64)m|=8;return m;}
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
  default:return 0xFF;
 }
}
struct RootlessCompositor::Impl{
 struct Entry{
   proto::WindowDescriptor desc{}; std::string title; Window win=0; GC gc=nullptr;
   std::vector<uint8_t> pixels; uint32_t pw=0,ph=0,stride=0; uint64_t frames=0; int client_w=0,client_h=0;
   int requested_w=0,requested_h=0; std::chrono::steady_clock::time_point resize_sent{};
   int client_x=0,client_y=0,requested_x=0,requested_y=0;
   std::chrono::steady_clock::time_point move_sent{};
 };
 InputCallbacks cb; XApi x; Display* dpy=nullptr; int screen=0; Atom wm_delete=0,wm_protocols=0;
 std::atomic<bool> running{false}; std::thread pump; mutable std::recursive_mutex mu;
 std::unordered_map<uint64_t,Entry> wins; std::unordered_map<Window,uint64_t> by_win;
 std::atomic<float> scale{1.0f},density{1.0f};
 void draw_locked(Entry& e){
   if(!dpy||!e.win||e.pixels.empty()||e.pw==0||e.ph==0)return;
   // XImage takes ownership of data in XDestroyImage; give it a copy.
   char* copy=static_cast<char*>(std::malloc(e.pixels.size())); if(!copy)return; std::memcpy(copy,e.pixels.data(),e.pixels.size());
   XImage* img=x.create_image(dpy,x.default_visual(dpy,screen),static_cast<unsigned>(x.default_depth(dpy,screen)),ZPixmap,0,copy,e.pw,e.ph,32,static_cast<int>(e.stride));
   if(!img){std::free(copy);return;}
   x.put_image(dpy,e.win,e.gc,img,0,0,0,0,e.pw,e.ph); x.destroy_image(img); x.flush(dpy);
 }
 void event_loop(){
   while(running){
     bool any=false;
     {std::lock_guard<std::recursive_mutex> lk(mu);
      if(cb.on_window_action){auto now=std::chrono::steady_clock::now();
       for(auto&kv:wins){auto&e=kv.second;
        if(e.client_w>0&&(std::abs(e.client_x-e.desc.bounds.x)>2||std::abs(e.client_y-e.desc.bounds.y)>2)&&
           (e.client_x!=e.requested_x||e.client_y!=e.requested_y)&&
           now-e.move_sent>std::chrono::milliseconds(250)){
         e.requested_x=e.client_x;e.requested_y=e.client_y;e.move_sent=now;
         proto::WindowActionEvent ae{};ae.window_id=kv.first;ae.action=static_cast<uint32_t>(proto::WindowActionKind::Move);
         ae.arg1=e.client_x;ae.arg2=e.client_y;cb.on_window_action(ae);}
        if(e.client_w>0&&e.client_h>0&&(e.client_w!=e.requested_w||e.client_h!=e.requested_h)&&
           (std::abs(e.client_w-e.desc.bounds.width)>2||std::abs(e.client_h-e.desc.bounds.height)>2)&&
           now-e.resize_sent>std::chrono::milliseconds(250)){
         e.requested_w=e.client_w;e.requested_h=e.client_h;e.resize_sent=now;
         proto::WindowActionEvent ae{};ae.window_id=kv.first;ae.action=static_cast<uint32_t>(proto::WindowActionKind::Resize);
         ae.arg1=e.client_w;ae.arg2=e.client_h;cb.on_window_action(ae);}}}
      while(dpy&&x.pending(dpy)>0){any=true;XEvent ev{};x.next_event(dpy,&ev);
       Window w=ev.xany.window; auto it=by_win.find(w); if(it==by_win.end())continue; uint64_t id=it->second;
       if(ev.type==Expose){auto wi=wins.find(id);if(wi!=wins.end())draw_locked(wi->second);}
       else if(ev.type==ConfigureNotify){auto wi=wins.find(id);if(wi!=wins.end()){wi->second.client_w=ev.xconfigure.width;wi->second.client_h=ev.xconfigure.height;wi->second.client_x=ev.xconfigure.x;wi->second.client_y=ev.xconfigure.y;}}
       else if((ev.type==KeyPress||ev.type==KeyRelease)&&cb.on_key){
         proto::InputKeyEvent ke{};ke.window_id=id;ke.vk_code=keysym_to_vk(x.lookup_keysym(&ev.xkey,0));ke.mac_keycode=vk_to_mac_keycode(ke.vk_code);
         ke.modifiers=mods(ev.xkey.state);ke.pressed=ev.type==KeyPress;cb.on_key(ke);
       } else if(ev.type==MotionNotify&&cb.on_mouse_move){
         proto::InputMouseMoveEvent me{};me.window_id=id;{auto wi=wins.find(id);int ox=wi==wins.end()?0:wi->second.desc.bounds.x;int oy=wi==wins.end()?0:wi->second.desc.bounds.y;me.x=ox+ev.xmotion.x;me.y=oy+ev.xmotion.y;}me.modifiers=mods(ev.xmotion.state);cb.on_mouse_move(me);
       } else if((ev.type==ButtonPress||ev.type==ButtonRelease)){
         unsigned b=ev.xbutton.button;
         if((b==4||b==5)&&ev.type==ButtonPress&&cb.on_scroll){proto::InputScrollEvent se{};se.window_id=id;{auto wi=wins.find(id);int ox=wi==wins.end()?0:wi->second.desc.bounds.x;int oy=wi==wins.end()?0:wi->second.desc.bounds.y;se.x=ox+ev.xbutton.x;se.y=oy+ev.xbutton.y;}se.delta_y=b==4?1.0f:-1.0f;se.modifiers=mods(ev.xbutton.state);cb.on_scroll(se);}
         else if(cb.on_mouse_button){proto::InputMouseButtonEvent be{};be.window_id=id;{auto wi=wins.find(id);int ox=wi==wins.end()?0:wi->second.desc.bounds.x;int oy=wi==wins.end()?0:wi->second.desc.bounds.y;be.x=ox+ev.xbutton.x;be.y=oy+ev.xbutton.y;}be.button=b==1?0:(b==3?1:(b==2?2:static_cast<uint8_t>(b)));be.pressed=ev.type==ButtonPress;be.modifiers=mods(ev.xbutton.state);cb.on_mouse_button(be);}
       } else if(ev.type==ClientMessage&&static_cast<Atom>(ev.xclient.data.l[0])==wm_delete&&cb.on_window_action){
         proto::WindowActionEvent ae{};ae.window_id=id;ae.action=static_cast<uint32_t>(proto::WindowActionKind::Close);cb.on_window_action(ae);
       } else if(ev.type==FocusIn&&cb.on_window_action){
         proto::WindowActionEvent ae{};ae.window_id=id;ae.action=static_cast<uint32_t>(proto::WindowActionKind::Focus);cb.on_window_action(ae);
       } else if(ev.type==FocusOut&&cb.on_focus_lost){cb.on_focus_lost(id);}
      }
     }
     if(!any)std::this_thread::sleep_for(std::chrono::milliseconds(8));
   }
 }
};
RootlessCompositor::RootlessCompositor():impl_(std::make_unique<Impl>()){}
RootlessCompositor::~RootlessCompositor(){stop();}
bool RootlessCompositor::start(InputCallbacks callbacks,std::string& err){
 if(impl_->running)return true; impl_->cb=std::move(callbacks);
 if(!impl_->x.load(err))return false;
 impl_->dpy=impl_->x.open_display(nullptr);
 if(!impl_->dpy){err="XOpenDisplay failed (DISPLAY/Xwayland unavailable)";return false;}
 impl_->screen=impl_->x.default_screen(impl_->dpy);
 impl_->wm_protocols=impl_->x.intern_atom(impl_->dpy,"WM_PROTOCOLS",0);
 impl_->wm_delete=impl_->x.intern_atom(impl_->dpy,"WM_DELETE_WINDOW",0);
 impl_->running=true; impl_->pump=std::thread([this]{impl_->event_loop();});
 // Windows tracked while headless get real X windows now.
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
 for(auto&kv:impl_->wins){if(kv.second.gc)impl_->x.free_gc(impl_->dpy,kv.second.gc);if(kv.second.win)impl_->x.destroy_window(impl_->dpy,kv.second.win);}
 impl_->wins.clear();impl_->by_win.clear();
 if(impl_->dpy)impl_->x.close_display(impl_->dpy);impl_->dpy=nullptr;
}
bool RootlessCompositor::is_running() const noexcept {return impl_->running.load();}
std::string RootlessCompositor::gpu_adapter_name() const {return "X11/Xwayland (software XImage present)";}
bool RootlessCompositor::create_or_update_window(const proto::WindowDescriptor& desc,const std::string& title){
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);
 auto& e=impl_->wins[desc.window_id]; bool is_new=e.win==0; e.desc=desc;e.title=title;
 int w=std::max(1,static_cast<int>(desc.bounds.width*impl_->scale.load()));int h=std::max(1,static_cast<int>(desc.bounds.height*impl_->scale.load()));
 if(is_new){
   if(!impl_->dpy){
     // Headless daemon: still track the summary (Manager /api/windows and
     // frames_presented are the rootless health signal), just no X window.
     // Entries are dropped by clear_windows() on guest disconnect/stop.
     return true;
   }
   e.win=impl_->x.create_simple_window(impl_->dpy,impl_->x.root_window(impl_->dpy,impl_->screen),desc.bounds.x,desc.bounds.y,static_cast<unsigned>(w),static_cast<unsigned>(h),0,0,0x202020);
   if(!e.win){impl_->wins.erase(desc.window_id);return false;}
   e.gc=impl_->x.create_gc(impl_->dpy,e.win,0,nullptr);
   impl_->x.select_input(impl_->dpy,e.win,KeyPressMask|KeyReleaseMask|ButtonPressMask|ButtonReleaseMask|PointerMotionMask|ExposureMask|StructureNotifyMask|FocusChangeMask);
   Atom proto_atom=impl_->wm_delete;impl_->x.set_wm_protocols(impl_->dpy,e.win,&proto_atom,1);
   impl_->by_win[e.win]=desc.window_id;e.client_w=w;e.client_h=h;
   e.client_x=desc.bounds.x;e.client_y=desc.bounds.y;
   e.requested_x=desc.bounds.x;e.requested_y=desc.bounds.y;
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
   if(desc.visible)impl_->x.map_window(impl_->dpy,e.win);
 } else {
   bool resize_pending=(e.requested_w>0&&(std::abs(w-e.requested_w)>2||std::abs(h-e.requested_h)>2)&&
                        std::chrono::steady_clock::now()-e.resize_sent<std::chrono::seconds(3));
   bool move_pending=((std::abs(desc.bounds.x-e.requested_x)>2||std::abs(desc.bounds.y-e.requested_y)>2)&&
                      std::chrono::steady_clock::now()-e.move_sent<std::chrono::seconds(3));
   int target_x=move_pending?e.client_x:desc.bounds.x;
   int target_y=move_pending?e.client_y:desc.bounds.y;
   if(!resize_pending)impl_->x.move_resize_window(impl_->dpy,e.win,target_x,target_y,static_cast<unsigned>(w),static_cast<unsigned>(h));
   else impl_->x.move_window(impl_->dpy,e.win,target_x,target_y);
   if(desc.visible)impl_->x.map_window(impl_->dpy,e.win);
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
 if(it->second.gc)impl_->x.free_gc(impl_->dpy,it->second.gc);if(it->second.win){impl_->by_win.erase(it->second.win);impl_->x.destroy_window(impl_->dpy,it->second.win);}
 impl_->wins.erase(it);if(impl_->dpy)impl_->x.flush(impl_->dpy);return true;
}
bool RootlessCompositor::present_bgra_frame(uint64_t id,uint32_t w,uint32_t h,uint32_t stride,const uint8_t* pixels,uint32_t dx,uint32_t dy,uint32_t dw,uint32_t dh){
 if(!pixels||w==0||h==0||stride<w*4)return false;
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);auto it=impl_->wins.find(id);
 if(it==impl_->wins.end()){
   proto::WindowDescriptor d{};d.window_id=id;d.bounds.width=static_cast<int>(w);d.bounds.height=static_cast<int>(h);d.visible=1;
   if(!create_or_update_window(d,"LSM"))return false;it=impl_->wins.find(id);if(it==impl_->wins.end())return false;
 }
 auto&e=it->second;
 if(e.pw!=w||e.ph!=h||e.stride!=stride){e.pw=w;e.ph=h;e.stride=stride;e.pixels.assign(static_cast<size_t>(stride)*h,0);}
 uint32_t x0=std::min(dx,w),y0=std::min(dy,h);uint32_t cw=dw?std::min(dw,w-x0):w-x0;uint32_t ch=dh?std::min(dh,h-y0):h-y0;
 if(dx==0&&dy==0&&cw==w&&ch==h)std::memcpy(e.pixels.data(),pixels,static_cast<size_t>(stride)*h);
 else for(uint32_t y=0;y<ch;++y)std::memcpy(&e.pixels[static_cast<size_t>(y0+y)*stride+x0*4],pixels+static_cast<size_t>(y0+y)*stride+x0*4,static_cast<size_t>(cw)*4);
 ++e.frames;impl_->draw_locked(e);return true;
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
 for(auto&kv:impl_->wins){
   if(kv.second.gc&&impl_->dpy)impl_->x.free_gc(impl_->dpy,kv.second.gc);
   if(kv.second.win&&impl_->dpy)impl_->x.destroy_window(impl_->dpy,kv.second.win);
 }
 impl_->wins.clear();impl_->by_win.clear();
 if(impl_->dpy)impl_->x.flush(impl_->dpy);
}
std::vector<WindowSummary> RootlessCompositor::list_windows() const {
 std::lock_guard<std::recursive_mutex> lk(impl_->mu);std::vector<WindowSummary> out;
 for(auto&kv:impl_->wins){auto&e=kv.second;out.push_back({kv.first,e.desc.pid,e.title,e.desc.bounds.x,e.desc.bounds.y,e.desc.bounds.width,e.desc.bounds.height,e.desc.visible!=0,e.desc.focused!=0,e.frames});}
 return out;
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
