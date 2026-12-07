#include "input_runtime.h"
#include "core.h"
#include "core_v2.h"
#include "mod_manifest.h"
#include "input_bindings.h"
#include "json.h"
#include "settings_schema.h"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <set>
namespace sdk_input {
namespace {
struct Action {swml_mod* owner;swml_handle handle;std::string name,topic,root;uintptr_t table;swml_input::Binding binding;uint32_t repeat;std::string initial;bool gameplay=false,native_row=false;uint64_t last=0;bool pressed=false;};
constexpr uintptr_t kGameplayTable=~uintptr_t(0)-14;
struct Key {uint32_t code,modifiers;bool down;};
struct Context {uintptr_t table;bool text_entry;};
std::mutex mutex;std::set<swml_mod*> owners;std::map<swml_handle,Action> actions;
std::map<uintptr_t,Context> contexts;std::array<bool,256> keys{};std::deque<Key> events,game_events;
std::set<uintptr_t> last_roots;std::atomic<bool> needed{false},ready{false};bool focused=false;uint64_t generation=1;
std::array<std::atomic<uint64_t>,16> table_filter{};
const NativeInputBackend* test_backend=nullptr;
const NativeInputBackend& backend(){return test_backend?*test_backend:native_input_backend();}
uint32_t modifiers(){return(keys[17]||keys[162]||keys[163]?1u:0u)|(keys[16]||keys[160]||keys[161]?2u:0u)|(keys[18]||keys[164]||keys[165]?4u:0u)|(keys[91]||keys[92]?8u:0u);}
// A binding whose key is itself a modifier key does not require that modifier to be absent.
uint32_t own_modifier(uint32_t key){return key==162||key==163?1u:key==160||key==161?2u:key==164||key==165?4u:key==91||key==92?8u:0u;}
// Held modifiers against a binding. A gameplay action on a plain key ignores them, like the game's own Controls keys:
// Shift is sprint, and a plain key pressed while running was taken as Shift+key and refused. Chords (Ctrl+K) and
// actions of a UI context still match exactly.
bool modifiers_match(const Action& action,uint32_t held){
    if(action.gameplay&&!action.binding.modifiers)return true;
    return(held&~own_modifier(action.binding.key))==action.binding.modifiers;
}
void clear_input(){keys.fill(false);events.clear();game_events.clear();contexts.clear();last_roots.clear();++generation;}
void emit(Action& action,uint32_t phase){
    swml_action_event event{sizeof(event),phase,action.binding.key,action.binding.modifiers,action.handle,generation};
    core_v2_api()->publish(action.owner,action.topic.c_str(),&event,sizeof(event));
}
void release(Action& action){if(action.pressed){action.pressed=false;emit(action,SWML_INPUT_RELEASE);}}
swml_result apply(Action& action,const char* chord,bool persist,bool notify_row=true){
    if(!chord||strnlen_s(chord,96)>=96)return SWML_INVALID;auto binding=swml_input::parse(chord);if(!binding)return SWML_INVALID;
    if(persist){
        // Through the settings store (overrides vs. shipped defaults), so the binding survives the next start.
        auto initial=swml_manifest::wide(action.initial);
        try{core_settings_set(action.owner,L"input",swml_manifest::wide(action.name),swml_manifest::wide(swml_input::format(*binding)),&initial);}
        catch(...){return SWML_IO_ERROR;}
    }
    if(action.binding.key==binding->key&&action.binding.modifiers==binding->modifiers)return SWML_OK;
    release(action);action.binding=*binding;
    if(notify_row&&action.native_row&&backend().row_set)backend().row_set(action.handle,*binding);
    return SWML_OK;
}
bool label_text(const char* value){
    if(!value||!*value||strnlen_s(value,64)>=64||!swml_json::valid_utf8(value))return false;
    for(const char* c=value;*c;++c)if(uint8_t(*c)<32)return false;
    return true;
}
bool game_action_name(const char* value){
    if(!value||!*value||strnlen_s(value,64)>=64)return false;
    for(const char* c=value;*c;++c)if(!((*c>='a'&&*c<='z')||(*c>='0'&&*c<='9')||*c=='_'))return false;
    return true;
}
}
void set_backend_for_tests(const NativeInputBackend* value){test_backend=value;}
void attach(swml_mod* mod){std::lock_guard lock(mutex);owners.insert(mod);}
void drop(swml_mod* mod){
    std::lock_guard lock(mutex);owners.erase(mod);
    for(auto it=actions.begin();it!=actions.end();)if(it->second.owner==mod){
        if(it->second.native_row&&backend().row_remove)backend().row_remove(it->first);
        core_v2_api()->cancel(mod,it->first);it=actions.erase(it);
    }else++it;
    needed.store(!actions.empty());if(actions.empty())clear_input();
}
bool requested(){return needed.load(std::memory_order_relaxed);}
bool available(){return ready.load();}
bool may_observe(uintptr_t table){size_t bit=(table>>3)&1023;return(table_filter[bit/64].load(std::memory_order_relaxed)&(1ull<<(bit%64)))!=0;}
swml_result action_register(swml_mod* mod,const swml_action_desc* d,swml_callback callback,void* user,swml_handle* out){
    if(out)*out=0;
    // SDK descs end at repeat_ms (SWML_ACTION_DESC_V1_SIZE); native_label/native_after are read only when present.
    if(!out||!d||d->size<SWML_ACTION_DESC_V1_SIZE||!callback||!d->name||!d->native_root_class||strnlen_s(d->name,80)>=80||
        strnlen_s(d->native_root_class,256)>=256||!*d->native_root_class||!swml_json::valid_utf8(d->native_root_class)||
        !swml_settings::name(d->name)||d->modifiers>15||(d->repeat_ms&&d->repeat_ms<50)||d->repeat_ms>60000)return SWML_INVALID;
    {
        std::lock_guard lock(mutex);if(!owners.contains(mod)||!std::string_view(d->name).starts_with(mod->id+"."))return SWML_DENIED;
    }
    const char* label=d->size>=offsetof(swml_action_desc,native_label)+sizeof(d->native_label)?d->native_label:nullptr;
    const char* after=d->size>=offsetof(swml_action_desc,native_after)+sizeof(d->native_after)?d->native_after:nullptr;
    if((label||after)&&(!label_text(label)||!game_action_name(after)))return SWML_INVALID;
    auto formatted=swml_input::format({d->key,d->modifiers});if(formatted.empty())return SWML_INVALID;
    const bool gameplay=!strcmp(d->native_root_class,SWML_INPUT_ROOT_GAMEPLAY);
    auto table=gameplay?kGameplayTable:backend().class_table(d->native_root_class);if(!table)return SWML_UNAVAILABLE;
    if(!(core_v2_api()->capabilities()&SWML_CAP_GAME_LOOP))return SWML_UNAVAILABLE;
    if(gameplay?!backend().gameplay||!backend().gameplay():!backend().enable||!backend().enable(mod))return SWML_UNAVAILABLE;
    std::lock_guard lock(mutex);if(!owners.contains(mod))return SWML_DENIED;
    if(actions.size()>=128)return SWML_LIMIT;
    for(const auto& [id,action]:actions){(void)id;if(action.name==d->name)return SWML_CONFLICT;}
    std::wstring override=swml_manifest::read(mod->settings,L"input",swml_manifest::wide(d->name).c_str(),swml_manifest::wide(formatted).c_str());
    auto binding=swml_input::parse(swml_manifest::utf8(override));if(!binding)return SWML_INVALID;
    auto topic=mod->id+".input."+std::string(d->name).substr(mod->id.size()+1);if(topic.size()>=SWML_NAME_CAPACITY)return SWML_LIMIT;
    swml_handle handle=0;auto result=core_v2_api()->subscribe(mod,topic.c_str(),callback,user,&handle);if(result!=SWML_OK)return result;
    auto& action=actions.emplace(handle,Action{mod,handle,d->name,topic,d->native_root_class,table,*binding,d->repeat_ms,formatted,gameplay}).first->second;
    // Without the native row (older game code, a server) the action still works; SWML_V4_CAP_INPUT_NATIVE_ROWS tells.
    if(label&&backend().row_add&&native_rows_available())action.native_row=backend().row_add(handle,label,after,*binding,{d->key,d->modifiers});
    if(!gameplay){size_t bit=(table>>3)&1023;table_filter[bit/64].fetch_or(1ull<<(bit%64),std::memory_order_relaxed);}
    needed.store(true);*out=handle;return SWML_OK;
}
swml_result rebind(swml_mod* mod,swml_handle handle,const char* chord){
    std::lock_guard lock(mutex);if(!owners.contains(mod))return SWML_DENIED;auto action=actions.find(handle);if(action==actions.end())return SWML_NOT_FOUND;
    if(action->second.owner!=mod)return SWML_DENIED;return apply(action->second,chord,true);
}
swml_result cancel(swml_mod* mod,swml_handle handle){
    std::lock_guard lock(mutex);if(!owners.contains(mod))return SWML_DENIED;auto action=actions.find(handle);if(action==actions.end())return SWML_NOT_FOUND;
    if(action->second.owner!=mod)return SWML_DENIED;if(action->second.native_row&&backend().row_remove)backend().row_remove(handle);
    auto result=core_v2_api()->cancel(mod,handle);actions.erase(action);needed.store(!actions.empty());
    if(actions.empty())clear_input();
    return result;
}
void setting_changed(swml_mod* mod,const char* key,const char* chord){
    std::lock_guard lock(mutex);for(auto& [id,action]:actions){(void)id;if(action.owner==mod&&action.name==key)apply(action,chord,false);}
}
bool native_rows_available(){return backend().rows_available&&backend().rows_available();}
void native_row_applied(swml_handle handle,swml_input::Binding binding,bool persist){
    auto chord=swml_input::format(binding);if(chord.empty())return;
    std::lock_guard lock(mutex);auto action=actions.find(handle);if(action==actions.end()||!action->second.native_row)return;
    apply(action->second,chord.c_str(),persist,false);
}
void gameplay_key(uint32_t vk,int32_t action){
    if(!vk||vk>=keys.size()||(action!=0&&action!=1)||!requested())return; // 2 = auto-repeat: held events are SWML's own
    std::lock_guard lock(mutex);if(!focused)return;
    if(game_events.size()>=256){game_events.clear();for(auto& [id,item]:actions){(void)id;if(item.gameplay)release(item);}return;}
    game_events.push_back({vk,modifiers(),action==1});
}
swml_result list(swml_mod* mod,char* out,uint32_t capacity,uint32_t* needed_out){
    if(needed_out)*needed_out=0;if(!needed_out||(!out&&capacity))return SWML_INVALID;
    std::lock_guard lock(mutex);if(!owners.contains(mod))return SWML_DENIED;swml_json::Value::Array list;
    for(const auto& [id,action]:actions)list.emplace_back(swml_json::Value::Object{{"name",action.name},{"owner",action.owner->id},{"root",action.root},{"binding",swml_input::format(action.binding)},{"handle",std::to_string(id)},{"native_row",action.native_row}});
    auto json=swml_json::dump(list);*needed_out=uint32_t(json.size()+1);if(capacity<*needed_out)return SWML_BUFFER_SMALL;memcpy(out,json.c_str(),*needed_out);return SWML_OK;
}
void window_ready(bool value){ready.store(value);if(!value)focus(false);}
void focus(bool value){std::lock_guard lock(mutex);if(focused!=value){++generation;focused=value;keys.fill(false);events.clear();game_events.clear();if(!value)for(auto& [id,action]:actions){(void)id;release(action);}}}
void key(uint32_t code,bool down){
    if(code>=keys.size())return;std::lock_guard lock(mutex);if(!focused||keys[code]==down)return;keys[code]=down;
    if(events.size()>=256){keys.fill(false);events.clear();++generation;for(auto& [id,action]:actions){(void)id;release(action);}return;}
    events.push_back({code,modifiers(),down});
}
void observe(uintptr_t object,uintptr_t table,bool text_entry){
    if(!requested()||!may_observe(table))return;std::lock_guard lock(mutex);
    bool interested=false;for(const auto& [id,action]:actions){(void)id;if(action.table==table)interested=true;}
    if(interested&&contexts.size()<256)contexts[object]={table,text_entry};
}
void forget(uintptr_t object){std::lock_guard lock(mutex);contexts.erase(object);}
void finish_frame(){
    if(!requested())return;std::lock_guard lock(mutex);std::set<uintptr_t> roots;
    for(const auto& [object,state]:contexts)if(!state.text_entry)roots.insert(object);
    if(roots!=last_roots){last_roots=std::move(roots);++generation;}
    auto now=core_v2_api()->now_ms();
    for(auto& [id,action]:actions){(void)id;bool allowed=focused&&ready.load();bool observed=action.gameplay;
        // Gameplay actions take their key edges from the game's own gameplay dispatch (game_events): it has
        // already applied the game's UI consumers, the pause menu and text-entry checks.
        if(!action.gameplay)for(const auto& [object,state]:contexts){(void)object;if(state.table==action.table&&!state.text_entry)observed=true;}
        allowed&=observed;if(!allowed||!action.binding.key){release(action);continue;}
        for(const auto& event:action.gameplay?game_events:events)if(event.code==action.binding.key){
            if(!event.down)release(action);
            else if(modifiers_match(action,event.modifiers)&&!action.pressed){action.pressed=true;action.last=now;emit(action,SWML_INPUT_PRESS);}
        }
        if(action.pressed&&(!modifiers_match(action,modifiers())||!keys[action.binding.key]))release(action);
        if(action.pressed&&action.repeat&&now-action.last>=action.repeat){action.last=now;emit(action,SWML_INPUT_HELD);}
    }
    events.clear();game_events.clear();contexts.clear();
}
}
