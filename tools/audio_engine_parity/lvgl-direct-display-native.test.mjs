import { mkdtempSync, readFileSync, writeFileSync } from "node:fs";
import { spawnSync } from "node:child_process";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const source = readFileSync(path.join(root, "main/features/display/display_lvgl.hpp"), "utf8");
function method(signature) {
  const start = source.indexOf(signature);
  if (start < 0) throw new Error(`Missing ${signature}`);
  let end = source.indexOf("{", start), depth = 1;
  while (depth && ++end < source.length) {
    if (source[end] === "{") ++depth;
    if (source[end] === "}") --depth;
  }
  if (depth) throw new Error(`Unclosed ${signature}`);
  return source.slice(start, end + 1);
}
const temporary = mkdtempSync(path.join(os.tmpdir(), "espressynth-direct-display-"));
writeFileSync(path.join(temporary, "test.cpp"), `
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#define APP_BOOT_SPLASH 1
#define ESP_LOGW(...) assert(false)
#define pdFALSE 0
#define pdTRUE 1
#define portMAX_DELAY 0xffffffffu
namespace CurrentBoard { constexpr uint32_t DISPLAY_NATIVE_WIDTH=1024,DISPLAY_NATIVE_HEIGHT=600; }
constexpr size_t kPixels=1024*600;
constexpr int LV_COLOR_FORMAT_RGB565=16,LV_EVENT_FLUSH_FINISH=1,LV_DISPLAY_RENDER_MODE_PARTIAL=0;
using esp_err_t=int; constexpr int ESP_OK=0;
const char *esp_err_to_name(int) { return ""; }
using esp_lcd_panel_handle_t=void *;
struct lv_area_t { int32_t x1,y1,x2,y2; };
int32_t lv_area_get_width(const lv_area_t *a) { return a->x2-a->x1+1; }
int32_t lv_area_get_height(const lv_area_t *a) { return a->y2-a->y1+1; }
struct lv_display_t { bool last=false; void *user=nullptr; void *strip=nullptr; int ready=0; } display;
struct lv_event_t { lv_display_t *target; } event{&display};
using FlushCallback=void (*)(lv_display_t *,const lv_area_t *,uint8_t *);
using EventCallback=void (*)(lv_event_t *);
FlushCallback flush=nullptr; EventCallback callback=nullptr;
void *lv_event_get_target(lv_event_t *e) { return e->target; }
bool lv_display_flush_is_last(lv_display_t *d) { return d->last; }
void lv_display_flush_ready(lv_display_t *d) { ++d->ready; }
void *lv_display_get_user_data(lv_display_t *d) { return d->user; }
void lv_display_set_user_data(lv_display_t *d,void *u) { d->user=u; }
void lv_display_set_color_format(lv_display_t *,int f) { assert(f==LV_COLOR_FORMAT_RGB565); }
void lv_display_set_flush_cb(lv_display_t *,FlushCallback cb) { flush=cb; }
void lv_display_set_buffers(lv_display_t *d,void *a,void *b,size_t bytes,int mode) {
 assert(a && !b && bytes==1024*8*2 && mode==LV_DISPLAY_RENDER_MODE_PARTIAL); d->strip=a;
}
void lv_display_add_event_cb(lv_display_t *d,EventCallback cb,int code,void *user) {
 assert(d==&display && code==LV_EVENT_FLUSH_FINISH && !user); callback=cb;
}
bool displayFails=false,stripFails=false; int openStrips=0;
lv_display_t *lv_display_create(uint32_t w,uint32_t h) { assert(w==1024 && h==600); return displayFails?nullptr:&display; }
constexpr int MALLOC_CAP_INTERNAL=1,MALLOC_CAP_DMA=2;
void *heap_caps_aligned_alloc(size_t,size_t n,int caps) { assert(caps==3); if (stripFails) return nullptr; ++openStrips; return std::malloc(n); }
void heap_caps_free(void *p) { if (p) --openStrips; std::free(p); }
// Panel: two frame buffers, and a finished frame whenever somebody waits for one.
uint16_t buffers[2][kPixels]; const void *shown=buffers[0]; void *panel=&display;
int esp_lcd_dpi_panel_get_frame_buffer(void *p,int n,void **a,void **b) { assert(p==panel && n==2); *a=buffers[0]; *b=buffers[1]; return ESP_OK; }
int esp_lcd_panel_draw_bitmap(void *p,int,int,int,int,const void *b) { assert(p==panel); shown=b; return ESP_OK; }
struct esp_lcd_dpi_panel_event_data_t {};
struct esp_lcd_dpi_panel_event_callbacks_t { bool (*on_frame_buf_complete)(void *,esp_lcd_dpi_panel_event_data_t *,void *); } registered;
int esp_lcd_dpi_panel_register_event_callbacks(void *,const esp_lcd_dpi_panel_event_callbacks_t *c,void *) { registered=*c; return ESP_OK; }
using BaseType_t=int; using SemaphoreHandle_t=int *; int semaphore=0,waits=0;
SemaphoreHandle_t xSemaphoreCreateBinary() { return &semaphore; }
void xSemaphoreGiveFromISR(SemaphoreHandle_t s,BaseType_t *) { *s=1; }
void xSemaphoreTake(SemaphoreHandle_t s,uint32_t ticks) { if (ticks) { registered.on_frame_buf_complete(panel,nullptr,nullptr); assert(*s); ++waits; } *s=0; }
// PPA: a plain block copy.
struct Picture { const void *buffer; uint32_t pic_w,pic_h,block_w,block_h,block_offset_x,block_offset_y; int srm_cm; };
struct Target { void *buffer; uint32_t buffer_size,pic_w,pic_h,block_offset_x,block_offset_y; int srm_cm; };
struct ppa_srm_oper_config_t { Picture in; Target out; int rotation_angle; float scale_x,scale_y; int mode; };
constexpr int PPA_SRM_COLOR_MODE_RGB565=1,PPA_SRM_ROTATION_ANGLE_0=0,PPA_TRANS_MODE_BLOCKING=0,PPA_OPERATION_SRM=0;
using ppa_client_handle_t=void *; struct ppa_client_config_t { int oper_type; };
int ppa_register_client(const ppa_client_config_t *,ppa_client_handle_t *c) { *c=&display; return ESP_OK; }
size_t copied=0;
int ppa_do_scale_rotate_mirror(ppa_client_handle_t,const ppa_srm_oper_config_t *c) {
 assert(c->scale_x==1 && c->scale_y==1 && c->mode==PPA_TRANS_MODE_BLOCKING && c->out.buffer!=shown); // never into the visible frame
 assert(c->out.block_offset_x+c->in.block_w<=c->out.pic_w && c->out.block_offset_y+c->in.block_h<=c->out.pic_h);
 for (uint32_t y=0;y<c->in.block_h;++y) for (uint32_t x=0;x<c->in.block_w;++x)
  static_cast<uint16_t *>(c->out.buffer)[(c->out.block_offset_y+y)*c->out.pic_w+c->out.block_offset_x+x]=
   static_cast<const uint16_t *>(c->in.buffer)[(c->in.block_offset_y+y)*c->in.pic_w+c->in.block_offset_x+x];
 copied+=c->in.block_w*c->in.block_h; return ESP_OK;
}
std::atomic<bool> s_splash_frame_pending{true};
std::atomic<uint32_t> s_splash_visible_since{0};
uint32_t tick=42;
uint32_t xTaskGetTickCount() { return tick; }
#define IRAM_ATTR
${source.slice(source.indexOf("constexpr int kStripLines"), source.indexOf("IRAM_ATTR bool on_dsi_frame_done("))}
${method("bool on_dsi_frame_done(")}
${method("void copy_to_frame_buffer(")}
${method("void add_dsi_area(")}
${method("void dsi_flush_cb(")}
${method("void on_direct_flush_finished(")}
${method("lv_display_t* create_direct_display(")}
uint16_t expected[kPixels];
// What LVGL does in partial mode: every area in strips of at most the buffer's size.
void frame(const lv_area_t *areas,int count,uint16_t color) {
 for (int a=0;a<count;++a) {
  const lv_area_t &area=areas[a]; const int32_t width=lv_area_get_width(&area), lines=1024*8/width;
  for (int32_t y=area.y1;y<=area.y2;y+=lines) {
   lv_area_t strip{area.x1,y,area.x2,y+lines-1<area.y2?y+lines-1:area.y2};
   uint16_t *px=static_cast<uint16_t *>(display.strip);
   for (int32_t row=strip.y1;row<=strip.y2;++row) for (int32_t x=strip.x1;x<=strip.x2;++x)
    *px++=expected[row*1024+x]=static_cast<uint16_t>(color+row*7+x);
   display.last=a==count-1 && strip.y2==area.y2;
   flush(&display,&strip,static_cast<uint8_t *>(display.strip));
   callback(&event);
  }
 }
}
int main() {
 stripFails=true; assert(create_direct_display(panel)==nullptr); stripFails=false;
 displayFails=true; assert(create_direct_display(panel)==nullptr && openStrips==0); displayFails=false;
 assert(create_direct_display(panel)==&display && display.user==panel);
 // Strips of one area merge into one, so the second copy is one piece per area.
 add_dsi_area({0,0,99,7}); add_dsi_area({0,8,99,15}); assert(s_dsi_area_count==1 && s_dsi_areas[0].y2==15);
 add_dsi_area({1,16,99,20}); assert(s_dsi_area_count==2); s_dsi_area_count=0;
 const lv_area_t full{0,0,1023,599},cells[3]={{40,100,89,484},{90,100,139,484},{900,3,1000,3}};
 lv_area_t many[40]; for (int i=0;i<40;++i) many[i]={i*20,i*14,i*20+9,i*14+9};
 // After every frame the visible buffer and the next one to draw into both hold the whole picture.
 auto check=[&]{ assert(!std::memcmp(buffers[0],expected,sizeof expected) && !std::memcmp(buffers[1],expected,sizeof expected)); };
 assert(s_splash_frame_pending);
 frame(&full,1,1); check(); assert(waits==1 && shown==buffers[1] && !s_splash_frame_pending && s_splash_visible_since==42);
 tick=80; copied=0; frame(cells,3,500); check(); assert(shown==buffers[0] && s_splash_visible_since==42);
 assert(copied==2*(50*385*2+101)); // only what changed, once per buffer
 frame(many,40,900); check(); // more areas than the list holds: the whole frame is copied
 std::puts("Native LVGL direct display: strips, dirty areas in both frame buffers, no write into the visible one, area overflow, splash completion and allocation failure passed");
}
`);
const run = (command, args) => {
  const result = spawnSync(command, args, { cwd: temporary, encoding: "utf8", windowsVerbatimArguments: command === "cmd.exe" });
  if (result.error) throw result.error;
  if (result.status !== 0) throw new Error(result.stdout + result.stderr);
  return result.stdout;
};
if (process.platform === "win32") {
  const vswhere = path.join(process.env["ProgramFiles(x86)"], "Microsoft Visual Studio/Installer/vswhere.exe");
  const installation = run(vswhere, ["-latest", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"]).trim();
  const vcvars = path.join(installation, "VC/Auxiliary/Build/vcvars64.bat");
  run("cmd.exe", ["/d", "/c", `call "${vcvars}" >nul && cl /nologo /EHsc /std:c++17 /Fe:test.exe test.cpp`]);
  console.log(run(path.join(temporary, "test.exe"), []).trim());
} else {
  run(process.env.CXX || "c++", ["-std=c++17", "test.cpp", "-o", "test"]);
  console.log(run(path.join(temporary, "test"), []).trim());
}
