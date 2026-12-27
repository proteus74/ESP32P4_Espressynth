// Runs the firmware's activity overlay and page view natively, with the cards of touch_ui_widgets.hpp they are built
// from. Only LVGL is a model.
import { copyFileSync, mkdirSync, mkdtempSync, readFileSync, writeFileSync } from "node:fs";
import { spawnSync } from "node:child_process";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const temporary = mkdtempSync(path.join(os.tmpdir(), "espressynth-knob-overlay-"));
const displayHeaders = ["touch_ui_theme.hpp", "touch_ui_widgets.hpp", "KnobActivityOverlay.h", "PageControlsView.h", "WidgetViewCard.h", "NoteSurfaceView.h"]
  .map((name) => `features/display/${name}`);
for (const file of [
  ...displayHeaders, "features/display/touch_ui.hpp", "features/display/NotePlayer.h", "features/display/PortDisplayLabels.h",
  "features/synth/KnobActivity.h", "features/synth/WidgetView.h",
  "audio/engine/NodeTypes.h", "audio/engine/LayerControls.h", "audio/engine/Panel.h",
]) {
  mkdirSync(path.dirname(path.join(temporary, file)), { recursive: true });
  copyFileSync(path.join(root, "main", file), path.join(temporary, file));
}
writeFileSync(path.join(temporary, "esp_attr.h"), "#define EXT_RAM_BSS_ATTR\n");
writeFileSync(path.join(temporary,"esp_heap_caps.h"),`#pragma once
#include <cstdlib>
constexpr int MALLOC_CAP_INTERNAL=1,MALLOC_CAP_8BIT=2,MALLOC_CAP_SPIRAM=4;
inline void *heap_caps_malloc(size_t bytes,int){return std::malloc(bytes);}
inline void heap_caps_free(void *p){std::free(p);}
`);
const bridge = readFileSync(path.join(root, "main/features/display/touch_ui.cpp"), "utf8");
const activityUpdate = bridge.slice(bridge.indexOf("void update_control_activity("), bridge.indexOf("void update_runtime_labels("));
const knob = readFileSync(path.join(root, "main/audio/engine/nodes/KnobNode.h"), "utf8");
const params = readFileSync(path.join(root, "main/audio/engine/PresetParser.h"), "utf8");
const knobParams = params.slice(params.indexOf("    // knob\n") >= 0 ? params.indexOf("    // knob\n") : params.indexOf("    // knob\r\n"), params.indexOf("    // button\n") >= 0 ? params.indexOf("    // button\n") : params.indexOf("    // button\r\n"));
const knobTypes = knob.slice(knob.indexOf("struct KnobControl"), knob.indexOf("inline void render("));
const knobBuild = knob.slice(knob.indexOf("inline void build("), knob.indexOf("inline void destroy("));
const knobParse = knob.slice(knob.indexOf("inline void parsePreset("), knob.lastIndexOf("} // namespace nodes::knob"));
for (const file of ["cJSON.h", "cJSON.c"])
  copyFileSync(path.join(root, "managed_components/espressif__cjson/cJSON", file), path.join(temporary, file));
mkdirSync(path.join(temporary, "freertos"));
mkdirSync(path.join(temporary, "src/misc"), { recursive: true });
writeFileSync(path.join(temporary, "freertos/FreeRTOS.h"), `#pragma once
constexpr int portMAX_DELAY=-1;
`);
writeFileSync(path.join(temporary, "freertos/semphr.h"), `#pragma once
using SemaphoreHandle_t=void *;
inline SemaphoreHandle_t xSemaphoreCreateMutex(){return nullptr;}
inline void xSemaphoreTake(SemaphoreHandle_t,int){}
inline void xSemaphoreGive(SemaphoreHandle_t){}
`);
writeFileSync(path.join(temporary, "src/misc/lv_area_private.h"), `#pragma once
`);
const theme = readFileSync(path.join(root, "main/features/display/touch_ui_theme.hpp"), "utf8");
const lvgl = `#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
enum lv_obj_flag_t : uint32_t { LV_OBJ_FLAG_CLICKABLE=1, LV_OBJ_FLAG_SCROLLABLE=2, LV_OBJ_FLAG_HIDDEN=4, LV_OBJ_FLAG_IGNORE_LAYOUT=8 };
enum lv_part_t : uint32_t { LV_PART_MAIN=0, LV_PART_SCROLLBAR=0x10000, LV_PART_INDICATOR=0x20000, LV_PART_KNOB=0x30000, LV_PART_ITEMS=0x50000, LV_PART_TEXTAREA_PLACEHOLDER=0x80000 };
enum lv_state_t : uint32_t { LV_STATE_DEFAULT=0, LV_STATE_CHECKED=1, LV_STATE_FOCUSED=2, LV_STATE_PRESSED=0x20, LV_STATE_DISABLED=0x80 };
enum lv_event_code_t { LV_EVENT_PRESSED=1, LV_EVENT_PRESSING, LV_EVENT_PRESS_LOST, LV_EVENT_LONG_PRESSED, LV_EVENT_LONG_PRESSED_REPEAT, LV_EVENT_CLICKED, LV_EVENT_RELEASED, LV_EVENT_DRAW_MAIN, LV_EVENT_DELETE };
enum lv_text_align_t { LV_TEXT_ALIGN_LEFT=1, LV_TEXT_ALIGN_CENTER, LV_TEXT_ALIGN_RIGHT };
enum lv_flex_flow_t { LV_FLEX_FLOW_ROW, LV_FLEX_FLOW_COLUMN, LV_FLEX_FLOW_ROW_WRAP };
enum lv_flex_align_t { LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER };
constexpr int LV_ALIGN_TOP_LEFT=1, LV_DIR_VER=1, LV_LABEL_LONG_MODE_CLIP=0, LV_ANIM_OFF=0, LV_BORDER_SIDE_BOTTOM=1, LV_GRAD_DIR_NONE=0,
              LV_OPA_TRANSP=0, LV_OPA_40=102, LV_OPA_60=153, LV_OPA_COVER=255, LV_RADIUS_CIRCLE=0x7fff, LV_SIZE_CONTENT=0,
              LV_COORD_MAX=0x7ffffff, LV_TEXT_FLAG_NONE=0, LV_TEXT_FLAG_EXPAND=2,
              LV_CHART_TYPE_SCATTER=1, LV_CHART_AXIS_PRIMARY_X=0, LV_CHART_AXIS_PRIMARY_Y=1;
#define LV_MIN(a,b) ((a)<(b) ? (a) : (b))
#define LV_MAX(a,b) ((a)>(b) ? (a) : (b))
#define LV_CLAMP(low,value,high) LV_MAX(low,LV_MIN(value,high))
#define LV_SYMBOL_CLOSE "\\xEF\\x80\\x8D"
#define LV_SYMBOL_UP "\\xEF\\x81\\xB7"
#define LV_SYMBOL_DOWN "\\xEF\\x81\\xB8"
inline int32_t LV_PCT(int32_t value){return value;}
using lv_style_selector_t=uint32_t;
struct lv_color_t {uint32_t hex;};
inline lv_color_t lv_color_hex(uint32_t value){return {value};}
inline lv_color_t lv_color_black(){return {0};}
inline lv_color_t lv_color_mix(lv_color_t a,lv_color_t,int){return a;}
struct lv_font_t {int32_t line_height;};
${[[12, 15], [14, 16], [16, 18], [18, 21], [24, 27], [28, 30], [30, 33], [36, 40], [40, 44], [48, 52]]
  .map(([size, height]) => `#define LV_FONT_MONTSERRAT_${size} 1\ninline const lv_font_t lv_font_montserrat_${size}{${height}};`).join("\n")}
#define LV_FONT_DEFAULT (&lv_font_montserrat_14)
inline int32_t lv_font_get_line_height(const lv_font_t *font){return font->line_height;}
struct lv_point_t {int32_t x,y;};
struct lv_area_t {int32_t x1,y1,x2,y2;};
inline int32_t lv_area_get_width(const lv_area_t *a){return a->x2-a->x1+1;}
inline int32_t lv_area_get_height(const lv_area_t *a){return a->y2-a->y1+1;}
inline bool lv_area_is_in(const lv_area_t *a,const lv_area_t *b,int){return a->x1>=b->x1 && a->y1>=b->y1 && a->x2<=b->x2 && a->y2<=b->y2;}
inline bool lv_area_is_point_on(const lv_area_t *a,const lv_point_t *p,int){return p->x>=a->x1 && p->x<=a->x2 && p->y>=a->y1 && p->y<=a->y2;}
inline void lv_text_get_size(lv_point_t *out,const char *text,const lv_font_t *font,int,int,int,int){*out={static_cast<int32_t>(strlen(text))*10,font->line_height};}
struct lv_style_t {};
struct lv_theme_t {};
struct lv_display_t {};
struct lv_indev_t {};
struct lv_layer_t {lv_area_t _clip_area;};
struct lv_draw_rect_dsc_t {lv_color_t bg_color;int32_t radius;};
struct lv_draw_label_dsc_t {const char *text;const lv_font_t *font;lv_color_t color;int text_local,align,flag;};
struct lv_draw_line_dsc_t {lv_color_t color;int width,round_start,round_end;struct {double x,y;} p1,p2;};
struct lv_obj_class_t {int unused;};
inline const lv_obj_class_t ${[...new Set(theme.match(/\blv_\w+_class\b/g))].map((name) => `${name}{0}`).join(",")};
struct lv_obj_t;
struct lv_event_t {lv_obj_t *target;lv_event_code_t code;void *user;lv_layer_t *layer;};
using lv_event_cb_t=void (*)(lv_event_t *);
struct lv_obj_t {
 struct Handler {lv_event_cb_t callback;lv_event_code_t code;void *user;};
 lv_obj_t *parent=nullptr; std::vector<lv_obj_t *> children; std::string text;
 int32_t x=0,y=0,width=0,height=0,value=0,minimum=0,maximum=100;
 uint32_t flags=LV_OBJ_FLAG_CLICKABLE|LV_OBJ_FLAG_SCROLLABLE,state=0; // as lv_obj_constructor()
 std::vector<Handler> handlers;
};
inline lv_obj_t top,screen;
inline int liveObjects=0,barWrites=0,labelWrites=0,chartWrites=0;
inline uint32_t tickMs=0;
inline lv_point_t finger{};
inline uint32_t lv_tick_get(){return tickMs;}
inline lv_obj_t *lv_layer_top(){return &top;}
inline lv_obj_t *lv_screen_active(){return &screen;}
inline int32_t lv_display_get_horizontal_resolution(void *){return 1024;}
inline int32_t lv_display_get_vertical_resolution(void *){return 600;}
inline lv_indev_t *lv_indev_active(){static lv_indev_t indev;return &indev;}
inline lv_indev_t *lv_indev_get_act(){return lv_indev_active();}
inline void lv_indev_get_point(lv_indev_t *,lv_point_t *point){*point=finger;}
inline void lv_event_send(lv_obj_t *obj,lv_event_code_t code){
 const auto handlers=obj->handlers;
 for(const auto &h:handlers)if(h.code==code){lv_event_t e{obj,code,h.user,nullptr};h.callback(&e);}
}
inline void lv_obj_add_event_cb(lv_obj_t *obj,lv_event_cb_t callback,lv_event_code_t code,void *user){obj->handlers.push_back({callback,code,user});}
inline void *lv_event_get_user_data(lv_event_t *e){return e->user;}
inline lv_event_code_t lv_event_get_code(lv_event_t *e){return e->code;}
inline void *lv_event_get_target(lv_event_t *e){return e->target;}
inline lv_obj_t *lv_event_get_target_obj(lv_event_t *e){return e->target;}
inline void *lv_event_get_current_target(lv_event_t *e){return e->target;}
inline lv_layer_t *lv_event_get_layer(lv_event_t *e){return e->layer;}
inline void lv_obj_add_flag(lv_obj_t *obj,lv_obj_flag_t flags){obj->flags|=flags;}
inline void lv_obj_remove_flag(lv_obj_t *obj,lv_obj_flag_t flags){obj->flags&=~flags;}
inline void lv_obj_clear_flag(lv_obj_t *obj,lv_obj_flag_t flags){obj->flags&=~flags;}
inline bool lv_obj_has_flag(const lv_obj_t *obj,lv_obj_flag_t flags){return (obj->flags&flags)!=0;}
inline void lv_obj_add_state(lv_obj_t *obj,lv_state_t state){obj->state|=state;}
inline void lv_obj_remove_state(lv_obj_t *obj,lv_state_t state){obj->state&=~state;}
inline bool lv_obj_has_state(const lv_obj_t *obj,lv_state_t state){return (obj->state&state)!=0;}
inline lv_obj_t *lv_obj_create(lv_obj_t *parent){auto *obj=new lv_obj_t;++liveObjects;obj->parent=parent;parent->children.push_back(obj);return obj;}
// The flags each constructor removes in the managed LVGL. A bar stays clickable!
inline lv_obj_t *lv_bar_create(lv_obj_t *parent){auto *obj=lv_obj_create(parent);lv_obj_remove_flag(obj,LV_OBJ_FLAG_SCROLLABLE);return obj;}
inline lv_obj_t *lv_button_create(lv_obj_t *parent){auto *obj=lv_obj_create(parent);lv_obj_remove_flag(obj,LV_OBJ_FLAG_SCROLLABLE);return obj;}
inline lv_obj_t *lv_label_create(lv_obj_t *parent){auto *obj=lv_obj_create(parent);lv_obj_remove_flag(obj,LV_OBJ_FLAG_CLICKABLE);return obj;}
inline lv_obj_t *lv_chart_create(lv_obj_t *parent){return lv_obj_create(parent);}
inline lv_obj_t *lv_msgbox_create(lv_obj_t *parent){return lv_obj_create(parent);}
inline lv_obj_t *lv_msgbox_add_title(lv_obj_t *box,const char *){return lv_label_create(box);}
inline lv_obj_t *lv_msgbox_add_header_button(lv_obj_t *box,const char *){return lv_button_create(box);}
inline lv_obj_t *lv_msgbox_get_content(lv_obj_t *box){return box;}
inline void lv_obj_delete(lv_obj_t *obj){
 lv_event_send(obj,LV_EVENT_DELETE);
 while(!obj->children.empty())lv_obj_delete(obj->children.back());
 auto &c=obj->parent->children;c.erase(std::find(c.begin(),c.end(),obj));delete obj;--liveObjects;
}
inline void lv_obj_set_parent(lv_obj_t *obj,lv_obj_t *parent){auto &c=obj->parent->children;c.erase(std::find(c.begin(),c.end(),obj));obj->parent=parent;parent->children.push_back(obj);}
inline lv_obj_t *lv_obj_get_parent(const lv_obj_t *obj){return obj->parent;}
inline lv_obj_t *lv_obj_get_screen(lv_obj_t *obj){while(obj->parent)obj=obj->parent;return obj;}
inline uint32_t lv_obj_get_child_count(const lv_obj_t *obj){return static_cast<uint32_t>(obj->children.size());}
inline lv_obj_t *lv_obj_get_child(const lv_obj_t *obj,int32_t i){return obj->children[i];}
inline bool lv_obj_check_type(const lv_obj_t *,const lv_obj_class_t *){return false;}
inline void lv_obj_set_pos(lv_obj_t *obj,int32_t x,int32_t y){obj->x=x;obj->y=y;}
inline void lv_obj_set_size(lv_obj_t *obj,int32_t w,int32_t h){obj->width=w;obj->height=h;}
inline int32_t lv_obj_get_width(const lv_obj_t *obj){return obj->width;}
inline void lv_obj_get_coords(const lv_obj_t *obj,lv_area_t *a){
 int32_t x=0,y=0;for(const auto *o=obj;o;o=o->parent){x+=o->x;y+=o->y;}
 *a={x,y,x+obj->width-1,y+obj->height-1};
}
inline bool lv_obj_is_visible(const lv_obj_t *obj){for(;obj;obj=obj->parent)if(lv_obj_has_flag(obj,LV_OBJ_FLAG_HIDDEN))return false;return true;}
inline bool lv_obj_area_is_visible(const lv_obj_t *obj,lv_area_t *){return lv_obj_is_visible(obj);}
inline int32_t lv_bar_get_value(const lv_obj_t *obj){return obj->value;}
inline void lv_bar_set_value(lv_obj_t *obj,int32_t value,int){obj->value=std::clamp(value,obj->minimum,obj->maximum);++barWrites;}
inline void lv_bar_set_range(lv_obj_t *obj,int32_t minimum,int32_t maximum){obj->minimum=minimum;obj->maximum=maximum;}
inline void lv_label_set_text(lv_obj_t *obj,const char *text){obj->text=text;++labelWrites;}
inline const char *lv_label_get_text(const lv_obj_t *obj){return obj->text.c_str();}
struct lv_chart_series_t {int x[6]={},y[6]={};};
inline lv_chart_series_t *lv_chart_add_series(lv_obj_t *,lv_color_t,int){static lv_chart_series_t series[64];static int next=0;return &series[next++];}
inline void lv_chart_set_series_value_by_id2(lv_obj_t *,lv_chart_series_t *s,uint32_t i,int x,int y){s->x[i]=x;s->y[i]=y;}
inline void lv_chart_refresh(lv_obj_t *){++chartWrites;}
inline lv_theme_t *lv_theme_default_init(lv_display_t *,lv_color_t,lv_color_t,bool,const lv_font_t *){static lv_theme_t theme;return &theme;}
inline lv_theme_t *lv_theme_create(){static lv_theme_t theme;return &theme;}
`;
// What only changes the look, the layout or the redraw does nothing here. Any other LVGL function the firmware starts
// to use has to be added to the model above (the compiler names it).
const withoutEffect = /^lv_(obj_set_style|style|theme|draw)_|^lv_(obj_(add_style|remove_style_all|align|center|invalidate|invalidate_area|update_layout|set_flex_flow|set_flex_align|set_flex_grow|set_scroll_dir|set_ext_click_area)|label_set_long_mode|chart_set_(type|point_count|range|div_line_count)|display_enable_invalidation|display_set_theme|screen_load|async_call|async_call_cancel|indev_set_long_press_repeat_time)$/;
const called = displayHeaders.map((file) => readFileSync(path.join(root, "main", file), "utf8")).join("\n").matchAll(/\b(lv_\w+)\(/g);
const stubs = [...new Set([...called].map((match) => match[1]))].filter((name) => withoutEffect.test(name) && !lvgl.includes(`${name}(`));
writeFileSync(path.join(temporary, "lvgl.h"), `${lvgl}${stubs.map((name) => `template<typename... T> inline void ${name}(T...) {}`).join("\n")}
`);
writeFileSync(path.join(temporary, "test.cpp"), `#include <cassert>
#include <cstring>
#include <cstdio>
#include <deque>
#include "features/display/KnobActivityOverlay.h"
#include "features/display/PageControlsView.h"
#include "cJSON.h"
#include "audio/engine/LayerControls.h"
namespace synth { constexpr int kKnobControlMax=16, kKnobLayerMax=4, kKnobOutputMax=64, kValueListMax=32; }
struct WidgetParams { ${knobParams} };
namespace presetparser {
 float getFloat(cJSON *p,const char *key,float fallback) { auto *v=cJSON_GetObjectItemCaseSensitive(p,key); return cJSON_IsNumber(v) ? static_cast<float>(v->valuedouble) : fallback; }
 int getInt(cJSON *p,const char *key,int fallback) { auto *v=cJSON_GetObjectItemCaseSensitive(p,key); return cJSON_IsNumber(v) ? v->valueint : fallback; }
 uint8_t getFloatArray(cJSON *p,const char *key,float *out,uint8_t maximum) { auto *a=cJSON_GetObjectItemCaseSensitive(p,key); uint8_t n=0; if(cJSON_IsArray(a)) for(int i=0;i<cJSON_GetArraySize(a) && n<maximum;++i) { auto *v=cJSON_GetArrayItem(a,i); out[n++]=cJSON_IsNumber(v) ? static_cast<float>(v->valuedouble) : 0; } return n; }
}
namespace nodes::knob { ${knobTypes} }
struct NodeInstance { nodes::knob::KnobState *knob; };
namespace nodes::knob { ${knobBuild} ${knobParse} }
int controlSends=0;
std::string lastSend;
extern "C" {
bool ui_send_control_param(const char *widget,uint8_t kind,uint8_t index,const char *key,float value) {
 char text[96];std::snprintf(text,sizeof(text),"%s/%d/%d/%s=%g",widget,kind,index,key,value);lastSend=text;++controlSends;return true;
}
float ui_vu_level(const char *) { return 0; }
void ui_watch_widgets(const char *const *,uint8_t) {}
bool ui_read_widget_view(uint8_t,const char *,WidgetView *,uint32_t *) { return false; }
void ui_send_midi(uint8_t,uint8_t,uint8_t) {}
bool ui_panel_page(const panel::Page *) { return true; }
bool ui_panel_assignment(panel::Assignment *,uint32_t *) { return false; }
void ui_panel_learn(const char *,uint8_t,int) {}
}
PageControlsView s_page_view;
KnobActivityOverlay s_knob_overlay;
std::deque<KnobActivity> activityQueue;
int64_t clockUs=0,readCostUs=0;
int64_t esp_timer_get_time() { return clockUs; }
extern "C" bool ui_read_knob_activity(KnobActivity *activity) {
 if(activityQueue.empty()) return false;
 *activity=activityQueue.front();activityQueue.pop_front();clockUs+=readCostUs;return true;
}
${activityUpdate}
KnobActivity event(const char *source,int control,const char *target,const char *port,int raw,int64_t time) {
 KnobActivity a; std::snprintf(a.sourceId,24,"%s",source); a.controlIndex=control; a.raw=raw; a.updatedUs=time;
 std::snprintf(a.name,48,"My Knob %d",control+1); std::snprintf(a.targetId,24,"%s",target);
 if(target[0]) std::snprintf(a.device,48,"Oscillator 1"); std::snprintf(a.port,16,"%s",port); a.targetValue=raw/127.0f*10.0f; return a;
}
lv_obj_t *card(int index) { return top.children[0]->children[index]; }
// The order in which touch_ui_widgets.hpp creates the parts of a Knob and a Button card.
enum Part { Control, Value, NodeValue, Name, Device, Port, Parts };
const std::string &text(lv_obj_t *root,Part part) { return root->children[part]->text; }
bool contentsInside(const lv_obj_t *root) {
 return std::all_of(root->children.begin(),root->children.end(),[root](const lv_obj_t *c) {
  return c->x>=0 && c->y>=0 && c->width>0 && c->height>0 && c->x+c->width<=root->width && c->y+c->height<=root->height;
 });
}
bool takesTouches(const lv_obj_t *obj) {
 return lv_obj_has_flag(obj,LV_OBJ_FLAG_CLICKABLE) || std::any_of(obj->children.begin(),obj->children.end(),takesTouches);
}
std::string describe(const lv_obj_t *obj) {
 char numbers[96];std::snprintf(numbers,sizeof(numbers),"[%p %d %d %d %d %d %u %u ",static_cast<const void *>(obj),obj->x,obj->y,obj->width,obj->height,obj->value,obj->flags,obj->state);
 std::string all=numbers+obj->text;for(const auto *c:obj->children)all+=describe(c);return all+"]";
}
// A finger on a bar where its raw value is raw.
void touchBar(lv_obj_t *bar,int raw,lv_event_code_t code) {
 lv_area_t area;lv_obj_get_coords(bar,&area);const int travel=area.x2-area.x1;
 finger={area.x1+(raw*travel+126)/127,area.y1+5};lv_event_send(bar,code);
}
int main() {
 // Real preset parser and native build preserve controller names without JS.
 auto *json=cJSON_Parse(R"({"labels":["Legacy Name"],"knobs":[{"raw":95}]})");
 WidgetParams p; nodes::knob::parsePreset(json,p); cJSON_Delete(json);
 nodes::knob::KnobState state; NodeInstance inst{&state}; nodes::knob::build(inst,p);
 assert(std::string(state.controls[0].label)=="Legacy Name" && state.controls[0].raw==95);
 json=cJSON_Parse(R"({"layerCount":2,"activeLayer":1,"layers":[{"labels":["Pitch","Gain"],"knobs":[{"raw":32},{"raw":64}]},{"labels":["Filter","Resonance"],"knobs":[{"raw":96},{"raw":127}]}]})");
 p={}; nodes::knob::parsePreset(json,p); cJSON_Delete(json); nodes::knob::build(inst,p);
 assert(state.count==2 && state.layerCount==2 && state.activeLayer==1);
 assert(std::string(state.controls[0].label)=="Pitch" && std::string(state.controls[17].label)=="Resonance");
 assert(state.controls[17].raw==127);
 json=cJSON_Parse(R"({"knobs":[{"raw":0}]})"); p={}; nodes::knob::parsePreset(json,p); cJSON_Delete(json);
 assert(p.knobs[0].label[0]==0);
 // The same card factories build the main screen: the overlay must leave its cards alone.
 const UiKnobCard screenKnob=ui_knob_card(&screen);const UiButtonCard screenButton=ui_button_card(&screen);const UiEnvelopeCard screenEnvelope=ui_envelope_card(&screen);
 lv_label_set_text(screenKnob.name,"Screen Knob");lv_label_set_text(screenButton.name,"Screen Button");lv_label_set_text(screenEnvelope.name,"Screen Envelope");
 lv_bar_set_value(screenKnob.bar,33,LV_ANIM_OFF);
 const std::string original=describe(&screen);liveObjects=0;
 KnobActivityOverlay overlay;
 overlay.tick(0); assert(liveObjects==0 && top.children.empty());
 overlay.update(event("knob-a",0,"osc-a","pitchCv",95,100));
 assert(top.children.size()==1 && top.children[0]->children.size()==1);
 assert(describe(&screen)==original);
 auto *first=card(0);
 assert(first->width==kUiCardWidth && first->height==kUiCardHeight && first->children.size()==Parts && contentsInside(first));
 assert(first->children[Control]->minimum==0 && first->children[Control]->maximum==127 && first->children[Control]->value==95);
 assert(text(first,Value)=="95" && text(first,Device)=="Oscillator 1");
 assert(text(first,Port)=="Pitch" && text(first,Name)=="My Knob 1");
 assert(text(first,NodeValue)=="7.48 V");
 // More directly connected inputs create separate cards.
 overlay.update(event("knob-a",0,"osc-a","gain",95,100));
 assert(top.children[0]->children.size()==2 && text(card(1),Port)=="Gain");
 assert(card(0)->children[Control]!=card(1)->children[Control]);
 overlay.update(event("knob-a",1,"osc-a","pitchCv",64,200));
 overlay.update(event("knob-b",0,"osc-a","pitchCv",127,300));
 assert(top.children[0]->children.size()==4 && text(card(3),Value)=="127");
 assert(describe(&screen)==original);
 // Repeated changes update existing objects and renew only that entry's timeout.
 overlay.update(event("knob-a",0,"osc-a","pitchCv",96,500000));
 assert(top.children[0]->children.size()==4 && card(0)==first && text(card(0),Value)=="96");
 overlay.tick(1000099); assert(top.children[0]->children.size()==4);
 overlay.tick(1000100); assert(top.children[0]->children.size()==3);
 overlay.tick(1000200); assert(top.children[0]->children.size()==2);
 overlay.tick(1000300); assert(top.children[0]->children.size()==1 && card(0)==first);
 overlay.tick(1499999); assert(liveObjects==8);
 overlay.tick(1500000); assert(liveObjects==0 && top.children.empty());
 // Unconnected controls still show their name/value without inventing a target.
 overlay.update(event("unconnected",0,"","",0,2000000));
 assert(text(card(0),Device)=="Not connected" && text(card(0),Port)=="--" && text(card(0),NodeValue).empty());
 overlay.clear(); assert(liveObjects==0);
 // A MIDI burst refreshes each card once, with its final value and latest idle deadline.
 overlay.update(event("fast",0,"osc","pitchCv",0,2100000));
 overlay.update(event("fast",0,"osc","gain",0,2100000));
 overlay.update(event("other",0,"osc","pitchCv",0,2100000));
 const int writesBefore=barWrites;
 for(int i=0;i<500;++i) {
  overlay.update(event("fast",0,"osc","pitchCv",i%128,2200000+i),true);
  overlay.update(event("fast",0,"osc","gain",i%128,2200000+i),true);
 }
 overlay.update(event("other",0,"osc","pitchCv",99,2200499),true);
 assert(barWrites==writesBefore);
 overlay.tick(2200500);
 assert(barWrites==writesBefore+3 && card(0)->children[0]->value==115 &&
        card(1)->children[0]->value==115 && card(2)->children[0]->value==99);
 overlay.tick(3200498); assert(liveObjects==22);
 overlay.tick(3200499); assert(liveObjects==0);
 // A many-target patch remains inside the screen, with row wrapping/scrolling.
 for(int i=0;i<14;++i) overlay.update(event("many",i,"target","gain",i,3000000));
 assert(top.children[0]->children.size()==14 && top.children[0]->width<=992 && top.children[0]->height<=568);
 overlay.clear(); assert(liveObjects==0 && describe(&screen)==original);
 // Button activity uses the button card: output value on the button, no bar.
 KnobActivity b=event("button-a",2,"osc-a","gain",127,4000000); b.isButton=true; b.sourceValue=5.0f; b.targetValue=2.5f;
 const int barsBefore=barWrites;overlay.update(b);assert(barWrites==barsBefore);
 auto *pad=card(0);
 assert(pad->width==kUiCardWidth && pad->height==kUiCardHeight && pad->children.size()==Parts && contentsInside(pad));
 assert(!takesTouches(top.children[0]));
 lv_area_t button,value;lv_obj_get_coords(pad->children[Control],&button);lv_obj_get_coords(pad->children[Value],&value);
 assert(text(pad,Value)=="5" && lv_area_is_in(&value,&button,0) && text(pad,Device)=="Oscillator 1");
 assert(text(pad,Port)=="Gain" && text(pad,Name)=="My Knob 3" && text(pad,NodeValue)=="2.50 V");
 assert(describe(&screen)==original);
 overlay.clear(); assert(liveObjects==0);
 // Heterogeneous cards share the panel; one envelope card per widget, with independent 2s expiry.
 KnobActivity envelope=event("env-a",0,"","",0,4500000);envelope.isEnvelope=true;strcpy(envelope.name,"Filter ADSR");
 envelope.envelope[0]={0,0};envelope.envelope[1]={200,1000};envelope.envelope[2]={400,700};
 envelope.envelope[3]={482,700};envelope.envelope[4]={800,0};envelope.envelope[5]=envelope.envelope[4];
 overlay.update(b);overlay.update(envelope);
 assert(top.children[0]->children.size()==2 && card(1)->width==kUiEnvelopeWidth && card(1)->height==kUiEnvelopeHeight && card(1)->children.size()==2 && contentsInside(card(1)));
 assert(card(1)->children[0]->text=="Filter ADSR" && !takesTouches(card(1)));
 auto *envelopeCard=card(1);const int chartBefore=chartWrites;
 for(int i=0;i<100;++i){envelope.envelope[1].x=i;envelope.updatedUs=4500000+i;overlay.update(envelope,true);}
 envelope.sourceId[4]='b';strcpy(envelope.name,"Amplitude Envelope");overlay.update(envelope,true);
 overlay.tick(4500100);assert(chartWrites==chartBefore+2 && top.children[0]->children.size()==3);
 assert(card(1)==envelopeCard && top.children[0]->width<=992);
 overlay.tick(5500100);assert(top.children[0]->children.size()==2);
 overlay.tick(6500098);assert(top.children[0]->children.size()==2);
 overlay.tick(6500099);assert(liveObjects==0 && top.children.empty());
 assert(describe(&screen)==original);
 // Real page cards take only the final value of each burst, including fan-out.
 lv_obj_t parent;
 UiPageControls controls{};controls.count=3;
 for(int i=0;i<3;++i) {
  auto &c=controls.controls[i];strcpy(c.widget_id,i==2 ? "button-page" : "page-knob");
  c.control_index=i==2 ? 2 : 0;c.raw=20;c.kind=i==2 ? UI_CONTROL_BUTTON : UI_CONTROL_KNOB;c.list_count=2;
 }
 s_page_view.show(&parent,controls);
 auto *pagePanel=parent.children[0];
 auto *barA=pagePanel->children[0]->children[0],*barB=pagePanel->children[1]->children[0];
 const int pageWritesBefore=barWrites;
 const int pageLabelsBefore=labelWrites;
 for(int i=0;i<500;++i) assert(s_page_view.apply(event("page-knob",0,"osc","gain",i%128,5000000+i),true));
 assert(barWrites==pageWritesBefore && labelWrites==pageLabelsBefore);
 s_page_view.tick();assert(barWrites==pageWritesBefore+2 && barA->value==115 && barB->value==115);
 s_page_view.tick();assert(barWrites==pageWritesBefore+2);
 // Touch stays immediate and keeps its raw value while older activity is queued.
 lv_obj_add_state(barA,LV_STATE_PRESSED);touchBar(barA,70,LV_EVENT_PRESSED);
 assert(controlSends==1 && lastSend=="page-knob/0/0/raw=70" && barA->value==70 && text(pagePanel->children[0],Value)=="70");
 touchBar(barA,70,LV_EVENT_PRESSING);assert(controlSends==1);
 s_page_view.apply(event("page-knob",0,"osc","gain",10,5100000),true);s_page_view.tick();
 assert(barA->value==70 && barB->value==10 && controlSends==1);
 lv_obj_remove_state(barA,LV_STATE_PRESSED);
 s_page_view.apply(event("page-knob",0,"osc","gain",95,5100001));assert(barA->value==95);
 // Display-only button notifications never resend presses to the audio engine.
 KnobActivity pageButton=event("button-page",2,"osc","gain",127,5200000);pageButton.isButton=true;
 pageButton.sourceValue=10;s_page_view.apply(pageButton,true);
 pageButton.sourceValue=0;s_page_view.apply(pageButton,true);s_page_view.tick();assert(controlSends==1);
 // Execute the real loop of touch_ui.cpp: budget yields with notifications still queued.
 clockUs=6000000;readCostUs=500;
 for(int i=0;i<10;++i) {auto a=event("page-knob",0,"osc","gain",i,clockUs);a.presetSequence=7;activityQueue.push_back(a);}
 const int queueWritesBefore=barWrites;
 update_control_activity(7);assert(activityQueue.size()==6 && barA->value==3 && barWrites==queueWritesBefore+2);
 update_control_activity(7);assert(activityQueue.size()==2 && barA->value==7);
 update_control_activity(7);assert(activityQueue.empty() && barA->value==9);
 // Stale events consume the same budget and cannot starve touch/render forever.
 for(int i=0;i<10;++i) {auto a=event("page-knob",0,"osc","gain",127,clockUs);a.presetSequence=6;activityQueue.push_back(a);}
 update_control_activity(7);assert(activityQueue.size()==6 && barA->value==9);activityQueue.clear();
 // Even a zero-cost clock is bounded by the 512-event cap; tail values survive.
 readCostUs=0;
 for(int i=0;i<600;++i) {auto a=event("page-knob",0,"osc","gain",i%128,clockUs);a.presetSequence=7;activityQueue.push_back(a);}
 update_control_activity(7);assert(activityQueue.size()==88 && barA->value==127);
 update_control_activity(7);assert(activityQueue.empty() && barA->value==87);
 // Multi-target overlays stay separate; expired/old-preset entries never reappear.
 auto a=event("outside",0,"osc","pitchCv",10,clockUs);a.presetSequence=7;activityQueue.push_back(a);
 a.targetId[0]='f';a.raw=20;activityQueue.push_back(a);
 a=event("expired",0,"","",127,clockUs-1000000);a.presetSequence=7;activityQueue.push_back(a);
 update_control_activity(7);assert(top.children.size()==1 && top.children[0]->children.size()==2);
 s_knob_overlay.clear();s_page_view.clear();assert(liveObjects==0 && controlSends==1);
 // Prepared page views retain widget/event addresses and current values on switch.
 s_page_view.show(&parent,controls,"A");auto *cachedA=parent.children[0];
 auto *cachedBarA=cachedA->children[0]->children[0];
 UiPageControls second=controls;for(auto &c:second.controls)strcpy(c.widget_id,"second-page");
 s_page_view.prepare(&parent,second,"B");assert(parent.children.size()==2 && !lv_obj_has_flag(cachedA,LV_OBJ_FLAG_HIDDEN));
 const int cachedObjects=liveObjects;
 assert(!s_page_view.apply(event("second-page",0,"osc","gain",85,7000000),true));
 s_page_view.show(&parent,second,"B");auto *cachedB=parent.children[1];
 assert(liveObjects==cachedObjects && cachedB->children[0]->children[0]->value==85);
 assert(lv_obj_has_flag(cachedA,LV_OBJ_FLAG_HIDDEN));
 s_page_view.show(&parent,controls,"A");assert(cachedA->children[0]->children[0]==cachedBarA && !cachedBarA->handlers.empty());
 assert(liveObjects==cachedObjects && !lv_obj_has_flag(cachedA,LV_OBJ_FLAG_HIDDEN));
 for(int i=0;i<20;++i) {char id[32];snprintf(id,sizeof(id),"page-%d",i);s_page_view.show(&parent,controls,id);}
 assert(parent.children.size()<=9);s_page_view.clear();assert(liveObjects==0);
 // First CC reuses widgets made at boot; expiry retains them for later bursts.
 {
  KnobActivityOverlay pooled;pooled.warmup();const int warmObjects=liveObjects;
  assert(top.children.size()==1 && lv_obj_has_flag(top.children[0],LV_OBJ_FLAG_HIDDEN));
  for(int i=0;i<300;++i)pooled.update(event("pooled",0,"osc","gain",i%128,8000000+i),true);
  assert(liveObjects==warmObjects);pooled.tick(8000300);
  assert(liveObjects==warmObjects+1 && top.children[1]->children[0]->children[0]->value==43);
  pooled.tick(9000300);assert(liveObjects==warmObjects && top.children.size()==1);
  KnobActivity press=event("pooled-button",1,"osc","gain",127,10000000);press.isButton=true;
  pooled.update(press);assert(liveObjects==warmObjects+1);pooled.clear();assert(liveObjects==warmObjects);
 }
 assert(liveObjects==0 && top.children.empty());
 assert(describe(&screen)==original);
 // Nothing on the overlay takes touches: they are meant for the page below it.
 overlay.update(event("touch",0,"osc","gain",1,11000000));assert(!takesTouches(top.children[0]));overlay.clear();
 std::puts("Native knob overlay: real cards, raw CC, names/targets, concurrent knobs, fan-out, independent 1s deletion, layout, untouched screen passed");
 std::puts("Native envelope overlay: concurrent ADSR/Envelope/button cards, coalescing, 2s expiry, layout and untouched screen passed");
 std::puts("Native page activity: batched refresh, touch priority, buttons, time budget, stale presets and queued tail values passed");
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
  run("cmd.exe", ["/d", "/c", `call "${vcvars}" >nul && cl /nologo /utf-8 /EHsc /std:c++20 /I. /Iaudio/engine /Fe:test.exe test.cpp cJSON.c`]);
  console.log(run(path.join(temporary, "test.exe"), []).trim());
} else {
  run(process.env.CXX || "c++", ["-std=c++20", "-I.", "-Iaudio/engine", "test.cpp", "cJSON.c", "-o", "test"]);
  console.log(run(path.join(temporary, "test"), []).trim());
}
