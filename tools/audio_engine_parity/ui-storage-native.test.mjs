import { copyFileSync, mkdirSync, mkdtempSync, readFileSync, writeFileSync } from "node:fs";
import { spawnSync } from "node:child_process";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const source = readFileSync(path.join(root, "main/features/display/touch_ui.cpp"), "utf8").replaceAll("\r\n", "\n");
const main = readFileSync(path.join(root, "main/main.cpp"), "utf8").replaceAll("\r\n", "\n");
function method(signature, text = source) {
  const start = text.indexOf(signature);
  if (start < 0) throw new Error(`Missing ${signature}`);
  let end = text.indexOf("{", start), depth = 1;
  while (depth && ++end < text.length) {
    if (text[end] === "{") ++depth;
    if (text[end] === "}") --depth;
  }
  if (depth) throw new Error(`Unclosed ${signature}`);
  return text.slice(start, end + 1);
}
const temporary = mkdtempSync(path.join(os.tmpdir(), "espressynth-ui-storage-"));
mkdirSync(path.join(temporary, "features/synth"), { recursive: true });
for (const [from, to] of [
  ["features/display/touch_ui.hpp", "touch_ui.hpp"],
  ["features/display/NotePlayer.h", "NotePlayer.h"],
  ["audio/engine/Panel.h", "Panel.h"],
  ["features/synth/KnobActivity.h", "features/synth/KnobActivity.h"],
  ["features/synth/WidgetView.h", "features/synth/WidgetView.h"],
  ["features/synth/PresetNames.hpp", "PresetNames.hpp"],
  ["features/synth/PresetPaths.h", "PresetPaths.h"],
]) copyFileSync(path.join(root, "main", from), path.join(temporary, to));
function between(from, to) {
  const start = source.indexOf(from), end = source.indexOf(to, start);
  if (start < 0 || end < 0) throw new Error(`Missing ${from} ... ${to}`);
  return source.slice(start, end);
}
const loader = between("enum class DataKind", "void release_notes(");
writeFileSync(path.join(temporary, "esp_heap_caps.h"), `#pragma once
#include <cstddef>
constexpr int MALLOC_CAP_SPIRAM=1,MALLOC_CAP_8BIT=2;
void *heap_caps_calloc(size_t n,size_t size,int);
void *heap_caps_malloc(size_t size,int);
void *heap_caps_realloc(void *p,size_t size,int);
void heap_caps_free(void *p);
`);
writeFileSync(path.join(temporary, "dirent.h"), `#pragma once
struct DIR {int index=0;};
struct dirent {char d_name[64];};
DIR *opendir(const char *);
dirent *readdir(DIR *);
void closedir(DIR *);
`);
writeFileSync(path.join(temporary, "strings.h"), `#pragma once
#include <cstring>
#ifdef _MSC_VER
#define strcasecmp _stricmp
#else
#include_next <strings.h>
#endif
`);
writeFileSync(path.join(temporary, "test.cpp"), `
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "touch_ui.hpp"
#include "PresetNames.hpp"
constexpr int pdTRUE=1,portMAX_DELAY=-1,LV_OBJ_FLAG_HIDDEN=1,LV_STATE_CHECKED=1,LV_STATE_FOCUSED=2;
thread_local bool workerThread=false;
struct StopWorker {};
struct Queue {
 size_t itemSize; size_t capacity=3; bool stop=false;
 std::mutex mutex; std::condition_variable changed;
 std::deque<std::vector<unsigned char>> entries;
 explicit Queue(size_t size):itemSize(size){}
};
using QueueHandle_t=Queue *;
int xQueueSend(Queue *q,const void *item,int timeout) {
 assert(workerThread || timeout==0);
 std::unique_lock lock(q->mutex);
 if(timeout==0 && q->entries.size()==q->capacity)return 0;
 q->changed.wait(lock,[&]{return q->stop || q->entries.size()<q->capacity;});
 if(q->stop)throw StopWorker{};
 const auto *bytes=static_cast<const unsigned char *>(item);
 q->entries.emplace_back(bytes,bytes+q->itemSize);q->changed.notify_all();return pdTRUE;
}
int xQueueReceive(Queue *q,void *item,int timeout) {
 assert(workerThread || timeout==0);
 std::unique_lock lock(q->mutex);
 if(timeout==0 && q->entries.empty())return 0;
 q->changed.wait(lock,[&]{return q->stop || !q->entries.empty();});
 if(q->stop)throw StopWorker{};
 memcpy(item,q->entries.front().data(),q->itemSize);q->entries.pop_front();q->changed.notify_all();return pdTRUE;
}
void waitEntries(Queue &q,size_t n) {
 std::unique_lock lock(q.mutex);
 assert(q.changed.wait_for(lock,std::chrono::seconds(3),[&]{return q.entries.size()>=n;}));
}
std::mutex allocationMutex;
std::set<void *> allocations;
std::atomic<bool> allocationFails{false},parseFails{false};
void *heap_caps_calloc(size_t n,size_t size,int) {
 if(allocationFails.exchange(false))return nullptr;
 void *p=calloc(n,size);std::lock_guard lock(allocationMutex);allocations.insert(p);return p;
}
void *presetCache=nullptr; // the only heap_caps_malloc(): kept by ui_list_presets() for good
void *heap_caps_malloc(size_t size,int) {
 assert(workerThread && presetCache==nullptr);
 presetCache=malloc(size);std::lock_guard lock(allocationMutex);allocations.insert(presetCache);return presetCache;
}
void *heap_caps_realloc(void *old,size_t size,int) {
 std::lock_guard lock(allocationMutex);if(old)assert(allocations.erase(old)==1);
 void *p=realloc(old,size);allocations.insert(p);return p;
}
void heap_caps_free(void *p) {
 if(!p)return;
 std::lock_guard lock(allocationMutex);assert(allocations.erase(p)==1);free(p);
}
#define ESP_LOGW(...) ((void)0)
struct lv_obj_t {int flags=0,state=0;std::string text;};
struct lv_event_t {};
lv_obj_t window,table,search,searchKeys,playButton,header,content,popup;
lv_obj_t *lv_win_get_content(lv_obj_t *){assert(!workerThread);return &content;}
lv_obj_t *lv_win_get_header(lv_obj_t *){assert(!workerThread);return &header;}
lv_obj_t *lv_msgbox_get_content(lv_obj_t *){assert(!workerThread);return &content;}
lv_obj_t *lv_label_create(lv_obj_t *){assert(!workerThread);return new lv_obj_t;}
void lv_label_set_text(lv_obj_t *o,const char *s){assert(!workerThread);o->text=s;}
void lv_obj_delete(lv_obj_t *o){assert(!workerThread);delete o;}
void lv_obj_clean(lv_obj_t *){assert(!workerThread);}
void lv_obj_set_flag(lv_obj_t *o,int f,bool on){assert(!workerThread);o->flags=on ? o->flags|f : o->flags&~f;}
void lv_obj_add_flag(lv_obj_t *o,int f){lv_obj_set_flag(o,f,true);}
bool lv_obj_has_flag(lv_obj_t *o,int f){return (o->flags&f)!=0;}
void lv_obj_set_state(lv_obj_t *o,int s,bool on){assert(!workerThread);o->state=on ? o->state|s : o->state&~s;}
void lv_obj_remove_state(lv_obj_t *o,int s){lv_obj_set_state(o,s,false);}
const char *lv_textarea_get_text(lv_obj_t *o){assert(!workerThread);return o->text.c_str();}
void lv_textarea_set_text(lv_obj_t *o,const char *s){assert(!workerThread);o->text=s;}
void lv_table_set_row_count(lv_obj_t *,int){assert(!workerThread);}
void lv_table_set_column_count(lv_obj_t *,int){assert(!workerThread);}
void lv_table_set_column_width(lv_obj_t *,int,int){assert(!workerThread);}
void lv_table_set_cell_value(lv_obj_t *o,int,int,const char *s){assert(!workerThread);o->text=s;}
struct UiStripRedraw {explicit UiStripRedraw(lv_obj_t *){assert(!workerThread);}~UiStripRedraw(){assert(!workerThread);}};
${between("struct Ui {", "} ui{};")}} ui{};
int32_t content_width(){return 839;}
struct PageView {
 int shows=0,clears=0,prepared=0;bool hidden=false;uint8_t value=0;
 void clear(){assert(!workerThread);++clears;}
 void show(lv_obj_t *,const UiPageControls &p,const char * = ""){assert(!workerThread);++shows;value=p.controls[0].raw;}
 void prepare(lv_obj_t *,const UiPageControls &,const char *){assert(!workerThread);++prepared;}
 void setHidden(bool h){assert(!workerThread);hidden=h;}
} s_page_view;
struct PlayPage {
 struct Settings {int value=0;};
 bool hidden=true;
 void setHidden(bool h){assert(!workerThread);hidden=h;}
} s_play_page;
${method("UiPresetList &preset_list(")}
UiTabList *s_tab_list=nullptr;
lv_obj_t *s_pages_box=nullptr,*s_page_loading=nullptr;
char s_page_id[32]={},s_reveal_preset[64]={};
uint32_t s_knob_preset_sequence=10,s_shown_layout_sequence=0;
UiPageControls *s_cached_pages[UI_TAB_CAPACITY]={};
bool s_page_requested[UI_TAB_CAPACITY]={};
bool s_page_fetching=false,s_tabs_fetching=false,s_presets_ready=false;
bool s_presets_open=false,s_play_open=false,s_reveal_loaded=false,s_file_busy=false;
UiPresetRequest s_file_request{};
std::atomic<PlayPage::Settings *> s_play_to_store{nullptr};
int64_t esp_timer_get_time(){return 1000000;}
${method("int cached_page_index(")}
${method("void clear_pages(")}
${method("void clear_page_cache(")}
int populatedPages=0,populatedPresets=0,finishedFiles=0;
void populate_pages(){assert(!workerThread);if(s_pages_box)++populatedPages;}
void populate_presets(){assert(!workerThread);++populatedPresets;}
void reveal_preset(){assert(!workerThread);}
void finish_file_action(){assert(!workerThread);++finishedFiles;s_file_busy=false;}
std::atomic<int> fileActions{0},storedSettings{0};
std::atomic<bool> batteryPresent{true};
extern "C" void ui_preset_action(UiPresetRequest *r){assert(workerThread);r->result=UI_PRESET_OK;++fileActions;}
extern "C" void ui_play_settings_store(char *data,size_t size){
 assert(workerThread && size==sizeof(PlayPage::Settings));storedSettings=reinterpret_cast<PlayPage::Settings *>(data)->value;heap_caps_free(data);
}
extern "C" bool ui_battery_read(UiBattery *out){assert(workerThread);out->percent=42;out->charging=true;return batteryPresent;}
std::mutex loadMutex;std::condition_variable loadChanged;
bool blockLoad=true,loadEntered=false;
extern "C" bool ui_list_page_controls(const char *page,UiPageControls *out){
 assert(workerThread);out->count=1;out->controls[0].raw=page[0];
 std::unique_lock lock(loadMutex);loadEntered=true;loadChanged.notify_all();
 loadChanged.wait(lock,[]{return !blockLoad;});return !parseFails.exchange(false);
}
extern "C" bool ui_list_tabs(UiTabList *out){assert(workerThread);out->count=2;strcpy(out->ids[0],"C");strcpy(out->ids[1],"D");return true;}
#define CONFIG_APP_ENABLE_SYNTH 1
std::atomic<unsigned> filesystemCalls{0},metadataReads{0};
std::atomic<const char *> bassDescription{"deep"};
DIR *opendir(const char *){assert(workerThread);++filesystemCalls;static DIR d;d.index=0;return &d;}
dirent *readdir(DIR *d){assert(workerThread);++filesystemCalls;static dirent e;if(d->index++)return nullptr;strcpy(e.d_name,"bass.json");return &e;}
void closedir(DIR *){assert(workerThread);++filesystemCalls;}
#define pdMS_TO_TICKS(ms) (ms)
void vTaskDelay(int){assert(workerThread);}
void read_preset_metadata(const char *path,UiPresetEntry *entry){
 assert(workerThread);++filesystemCalls;++metadataReads;
 if(strcmp(path,"/littlefs/presets/bass.json")==0)strcpy(entry->description,bassDescription.load());
}
namespace presetpaths {
 const char *unnamedPath(){return "/littlefs/presets/current.json";}
 bool isSafeName(const char *){return true;}
 void pathForName(const char *name,char *out,size_t n){snprintf(out,n,"%s/%s.json",kDir,name);}
 void resolveActivePath(char *out,size_t n,char *name,size_t m){assert(workerThread);++filesystemCalls;pathForName("bass",out,n);snprintf(name,m,"bass");}
}
${main.match(/std::atomic<uint32_t> s_preset_position[^;]+;/)[0]}
${method('extern "C" bool ui_list_presets(', main)}
namespace synth {
 struct Takeover {int direction(uint32_t){return 0;}};
 struct Clock {Takeover takeover;};Clock &masterClock(){static Clock c;return c;}
 struct Transport {bool running(){return true;}bool external(){return false;}bool clockPresent(){return false;}};
 Transport &transport(){static Transport t;return t;}
 struct Settings {float volume=1;Takeover volumeTakeover;};Settings &deviceSettings(){static Settings s;return s;}
 float masterTempo(){return 120;}
}
namespace Feature::Synth {
 struct Engine {
  uint32_t sequence=10;float audioCoreLoadPercent(){return 10;}
  struct Voices {uint16_t active=0,maximum=8;};Voices midiVoiceUsage(){return {};}
  uint32_t presetChangeSequence(){return sequence;}
  void readCurrentPresetName(char *out,size_t n){snprintf(out,n,"bass");}
 };
 Engine &engine(){static Engine e;return e;}
 uint32_t dma_underrun_count(){return 0;}
}
struct SynthEngine {using MidiVoiceUsageSnapshot=Feature::Synth::Engine::Voices;};
${method('extern "C" bool ui_synth_status(', main)}
${loader}
${method("void hide_search_keys(")}
${method("void show_window_content(")}
${method("void show_page(")}
${method("void action_back_to_main(")}
${method("void show_preset_list(")}
${method("void start_file_action(")}
${method("void apply_data_results(")}
int main(){
 Queue requests(sizeof(DataRequest)),results(sizeof(DataResult));s_data_requests=&requests;s_data_results=&results;
 std::thread worker([]{workerThread=true;try{data_worker(nullptr);}catch(const StopWorker &){};});
 ui.window=&window;ui.presets=&table;ui.search=&search;ui.search_keys=&searchKeys;ui.play=&playButton;
 table.flags=searchKeys.flags=LV_OBJ_FLAG_HIDDEN;
 // File I/O may block while the UI can request a different page and run Back.
 strcpy(s_page_id,"A");show_page();dispatch_data_requests();
 {std::unique_lock lock(loadMutex);assert(loadChanged.wait_for(lock,std::chrono::seconds(3),[]{return loadEntered;}));}
 strcpy(s_page_id,"B");show_page();dispatch_data_requests();
 action_back_to_main(nullptr);apply_data_results();assert(s_page_view.shows==0);
 {std::lock_guard lock(loadMutex);blockLoad=false;loadChanged.notify_all();}
 waitEntries(results,2);apply_data_results();
 assert(s_page_view.shows==1 && s_page_view.value=='B' && s_page_loading==nullptr);
 // Results from a previous preset never rebuild controls in the new preset.
 strcpy(s_page_id,"C");show_page();dispatch_data_requests();waitEntries(results,1);
 ++s_knob_preset_sequence;apply_data_results();assert(s_page_view.shows==1);
 show_page();dispatch_data_requests();waitEntries(results,1);
 // The same preset with a newly drawn page layout: also stale.
 ++s_shown_layout_sequence;apply_data_results();assert(s_page_view.shows==1);
 show_page();dispatch_data_requests();waitEntries(results,1);apply_data_results();assert(s_page_view.value=='C');
 // A closed popup cannot reopen when its result arrives; tab IDs remain owned by UI.
 s_page_id[0]='\\0'; // as after a preset change
 request_data(DataKind::Tabs);dispatch_data_requests();waitEntries(results,1);apply_data_results();
 assert(s_tab_list && populatedPages==0);
 // The preset starts on its first page, asked for as soon as its tab is known.
 assert(strcmp(s_page_id,"C")==0 && s_data_pending[0] && s_page_loading && s_page_loading->text=="Loading page...");
 dispatch_data_requests();waitEntries(results,1);apply_data_results();
 assert(s_page_view.value=='C' && s_page_loading==nullptr && s_cached_pages[0]);
 s_pages_box=&popup;request_data(DataKind::Tabs);dispatch_data_requests();waitEntries(results,1);apply_data_results();
 assert(populatedPages==1);
 request_data(DataKind::Presets);dispatch_data_requests();waitEntries(results,1);apply_data_results();
 assert(preset_list().count==2 && populatedPresets==1 && metadataReads==2);
 assert(strcmp(preset_list().entries[1].file_name,"bass")==0 && strcmp(preset_list().entries[1].description,"deep")==0);
 // Status polling reads the worker's cached position, even after a preset change.
 unsigned reads=filesystemCalls;UiSynthStatus status{};
 assert(ui_synth_status(&status) && status.preset_number==2 && status.preset_count==2);
 ++Feature::Synth::engine().sequence;assert(ui_synth_status(&status));
 assert(filesystemCalls==reads);
 // Pending selections coalesce to the latest page without filling the queue.
 for(char c='D';c<='Z';++c){s_page_id[0]=c;request_data(DataKind::Page);}
 dispatch_data_requests();waitEntries(results,1);apply_data_results();assert(s_page_view.value=='Z');
 // Queue saturation never blocks UI; unsent requests retry on the next timer tick.
 {std::lock_guard lock(requests.mutex);requests.capacity=0;}
 request_data(DataKind::Page);dispatch_data_requests();assert(s_data_pending[0]);
 {std::lock_guard lock(requests.mutex);requests.capacity=3;requests.changed.notify_all();}
 dispatch_data_requests();waitEntries(results,1);apply_data_results();assert(!s_data_pending[0]);
 // Allocation and parser failures clear the loading state with a visible error.
 allocationFails=true;show_page();dispatch_data_requests();waitEntries(results,1);apply_data_results();
 assert(s_page_loading && s_page_loading->text=="Could not load the page");
 parseFails=true;show_page();dispatch_data_requests();waitEntries(results,1);apply_data_results();
 assert(s_page_loading && s_page_loading->text=="Could not load the page");
 // The preset list hides the page's loading label, closing the list brings it back.
 show_preset_list();
 assert(lv_obj_has_flag(s_page_loading,LV_OBJ_FLAG_HIDDEN) && s_page_view.hidden && !lv_obj_has_flag(&table,LV_OBJ_FLAG_HIDDEN));
 action_back_to_main(nullptr);
 assert(!lv_obj_has_flag(s_page_loading,LV_OBJ_FLAG_HIDDEN) && lv_obj_has_flag(&table,LV_OBJ_FLAG_HIDDEN));
 show_page();dispatch_data_requests();waitEntries(results,2);apply_data_results(); // the page and the preset list
 assert(s_page_loading==nullptr && !s_page_view.hidden && populatedPresets==1);
 // Cached pages open immediately; background preparation preserves selection.
 strcpy(s_page_id,"C");assert(s_cached_pages[0] && !s_cached_pages[1] && !s_page_fetching);
 auto generation=s_data_generation[0].load();show_page();
 assert(s_data_generation[0]==generation && s_page_loading==nullptr && s_page_view.value=='C');
 int shows=s_page_view.shows;prefetch_pages();dispatch_data_requests();waitEntries(results,1);apply_data_results();
 assert(s_cached_pages[1] && s_page_view.prepared==1 && s_page_view.shows==shows && s_page_view.value=='C');
 strcpy(s_page_id,"D");show_page();assert(s_page_view.value=='D' && s_page_loading==nullptr);
 // Identical preset metadata keeps existing table rows intact, without opening the files again.
 request_data(DataKind::Presets);dispatch_data_requests();waitEntries(results,1);apply_data_results();
 assert(s_presets_ready && populatedPresets==1 && metadataReads==2);
 // A changed preset: only its own file is opened.
 bassDescription="bright";presetnames::contentChanged("/littlefs/presets/bass.json");
 request_data(DataKind::Presets);dispatch_data_requests();waitEntries(results,1);apply_data_results();
 assert(populatedPresets==2 && metadataReads==3 && strcmp(preset_list().entries[1].description,"bright")==0);
 // Preset files, play settings and the battery (I2C) are the worker's, too. One file action at a
 // time; its result counts even when another preset has been loaded meanwhile.
 start_file_action(UI_PRESET_DELETE,"bass");start_file_action(UI_PRESET_DELETE,"other");
 assert(s_file_busy && strcmp(s_file_request.name,"bass")==0);
 dispatch_data_requests();waitEntries(results,1);++s_knob_preset_sequence;apply_data_results();
 assert(fileActions==1 && finishedFiles==1 && !s_file_busy);
 const auto eventually=[](auto done){for(int i=0;i<3000 && !done();++i)std::this_thread::sleep_for(std::chrono::milliseconds(1));return done();};
 auto *settings=static_cast<PlayPage::Settings *>(heap_caps_calloc(1,sizeof(PlayPage::Settings),0));
 settings->value=7;s_play_to_store=settings;request_data(DataKind::PlaySettings);dispatch_data_requests();
 assert(eventually([]{return storedSettings==7;}) && s_play_to_store==nullptr);
 request_data(DataKind::Battery);dispatch_data_requests();
 assert(eventually([]{return s_battery==42+kBatteryCharging;}));
 batteryPresent=false;request_data(DataKind::Battery);dispatch_data_requests();
 assert(eventually([]{return s_battery==-1;}));
 {std::lock_guard lock(requests.mutex);requests.stop=true;requests.changed.notify_all();}
 worker.join();clear_page_cache();
 // Only the two preset lists that are kept on purpose are left.
 assert(allocations==(std::set<void *>{&preset_list(),presetCache}));
 puts("PASS UI storage: blocked I/O, rapid selection, stale presets, popup ownership, queue backpressure, loading failures, page cache, preset metadata, file actions and battery");
}
`);
function run(command, args) {
  const result = spawnSync(command, args, { cwd: temporary, encoding: "utf8", windowsVerbatimArguments: command === "cmd.exe", timeout: 30000 });
  if (result.error) throw result.error;
  if (result.status !== 0) throw new Error(result.stdout + result.stderr);
  return result.stdout;
}
if (process.platform === "win32") {
  const vswhere = path.join(process.env["ProgramFiles(x86)"], "Microsoft Visual Studio/Installer/vswhere.exe");
  const installation = run(vswhere, ["-latest", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"]).trim();
  const vcvars = path.join(installation, "VC/Auxiliary/Build/vcvars64.bat");
  run("cmd.exe", ["/d", "/c", `call "${vcvars}" >nul && cl /nologo /EHsc /utf-8 /std:c++17 /I. /Fe:test.exe test.cpp`]);
  console.log(run(path.join(temporary, "test.exe"), []).trim());
} else {
  run(process.env.CXX || "c++", ["-std=c++17", "-pthread", "-I.", "test.cpp", "-o", "test"]);
  console.log(run(path.join(temporary, "test"), []).trim());
}
