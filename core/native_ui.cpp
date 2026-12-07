#include "core.h"
#include "core_v3.h"
#include "native_ui.h"
#include "native_ui_signatures.h"
#include "native_ui_controls.h"
#include "json.h"
#include "input_runtime.h"
#include "native_ui_update.h"
#include "native_text.h"
#include "native_button.h"
#include "resolve.h"
#include <array>
#include <atomic>
#include <cstring>
#include <charconv>
#include <map>
#include <mutex>
#include <new>
#include <set>
#include <string>

namespace {
// Raw field access by byte offset is intended here.
// cppcheck-suppress invalidPointerCast
template<class T> T& field(void* p, size_t offset) { return *reinterpret_cast<T*>(static_cast<uint8_t*>(p) + offset); }
struct String { char* data; uint32_t length, capacity; };
struct Ring { void** data; uint32_t capacity, head, count; };
using Alloc = void*(*)(size_t);
using Free = void(*)(void*, size_t);
using StringFree = void(*)(void*);
using Reserve = void(*)(String*, uint32_t);
using Container = void*(*)(void*, float, float, float, float, uint32_t, uint32_t);
using Text = void*(*)(void*, float, float, float, float, uint32_t, String*, uint32_t, uint32_t, float, float, uint8_t);
using Button = void*(*)(void*, float, float, float, float, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint8_t);
using Attach = void*(*)(void*, uintptr_t, void*);
using SetText = void(*)(void*, uintptr_t, const String*);
using LayoutText = void(*)(void*, uintptr_t);
using ResizeButton = void(*)(void*, uintptr_t, float, float);
using Update = void(*)(void*, uintptr_t, uintptr_t);
using Destroy = void(*)(void*);
using Press = void(*)(void*, uintptr_t, uintptr_t, uintptr_t);
Alloc allocate; Free release; Reserve reserve_string;
StringFree release_string;
struct HeapBlock {
    void* pointer; size_t size;
    explicit HeapBlock(size_t bytes) : pointer(allocate(bytes)), size(bytes) {
        if (!pointer) throw std::bad_alloc();
        // Native initialization may construct child objects after the constructor.
        // Zero unused pointers so interrupted initialization remains destructible.
        memset(pointer,0,size);
    }
    ~HeapBlock() { if (pointer) release(pointer, size); }
    void* take() { void* p = pointer; pointer = nullptr; return p; }
};
struct TemporaryString {
    String value{};
    ~TemporaryString() { if (value.data && value.capacity) release_string(value.data); }
};
Container container_ctor; Text text_ctor; Button button_ctor; Attach attach_child;
SetText set_text_native; LayoutText layout_text;
ResizeButton resize_button;
Update original_update; Destroy original_destroy; Press original_press;
using TextDraw=void(*)(void*,uintptr_t,uintptr_t,uintptr_t,float,float);
TextDraw original_text_draw;
TextDraw original_base_text_draw;
SetText set_base_text;
using BaseTextDelete=void*(*)(void*,uint64_t);
BaseTextDelete original_base_text_delete;
uintptr_t container_table = 0;
std::mutex init_mutex;
std::atomic<bool> ready{false};
bool attempted = false;
using Checkbox = void*(*)(void*,float,float,float,uint32_t);
using Slider = void*(*)(void*,float,float,float,float,uint32_t,float,float,float,String*);
using Edit = void*(*)(void*,float,float,float,float,uint32_t,String*,uint32_t);
using SliderGet = float(*)(void*);
using SliderSet = void(*)(void*,uintptr_t,float);
using EditSet = void(*)(void*,uintptr_t,String*);
using EditFilter = void(*)(void*,String*);
Checkbox checkbox_ctor; Slider slider_ctor; Edit edit_ctor; SliderGet slider_get; SliderSet slider_set;
EditSet edit_set; EditFilter edit_filter;
// Named controls (photo mode rows). Ctors are (this, x, y, w, h, anchor, label, ...); both consume their strings.
using NamedSlider = void*(*)(void*,float,float,float,float,uint32_t,String*,float,float,float,String*);
using NamedToggle = void*(*)(void*,float,float,float,float,uint32_t,String*,uint32_t);
using ToggleItem = void(*)(void*,uintptr_t,uint8_t,String*); // (selector, application, value, consumed text)
using SetIndex = void(*)(void*,uint32_t);
using LocGet = String*(*)(String*,int32_t);
using LocTable = const uint8_t*(*)();
NamedSlider named_slider_ctor; NamedToggle named_toggle_ctor; ToggleItem toggle_item; SetIndex toggle_set_index;
LocGet loc_get; bool loc_ok = false;
ResizeButton resize_rounded;
struct NativeLayoutChanged {}; // thrown when a created control's native children are not the signed layout
std::map<uint32_t,uintptr_t> control_tables;
std::set<uint32_t> attempted_controls;

bool matches(uintptr_t address, const char* pattern) {
    const auto* data = reinterpret_cast<const uint8_t*>(address);
    for (const char* p = pattern; *p;) {
        if (*p == ' ') { ++p; continue; }
        if (*p == '?') { p += 2; ++data; continue; }
        auto hex = [](char c) { return c <= '9' ? c - '0' : c - 'A' + 10; };
        if (*data++ != ((hex(p[0]) << 4) | hex(p[1]))) return false;
        p += 2;
    }
    return true;
}
uintptr_t relative_call(uintptr_t at) {
    if (*reinterpret_cast<const uint8_t*>(at) != 0xe8) return 0;
    int32_t delta = 0; memcpy(&delta, reinterpret_cast<const void*>(at + 1), 4);
    return at + 5 + delta;
}
void update_hook(void* object, uintptr_t traversal, uintptr_t application) {
    native_ui_update(original_update, object, traversal, application, sdk_input::native_observe, sdk_ui::update);
}
void text_draw_hook(void* object,uintptr_t traversal,uintptr_t application,uintptr_t draw,float x,float y) {
    sdk_ui::update(object,application);
    original_text_draw(object,traversal,application,draw,x,y);
}
void base_text_draw_hook(void* object,uintptr_t traversal,uintptr_t application,uintptr_t draw,float x,float y) {
    sdk_ui::update(object,application);
    original_base_text_draw(object,traversal,application,draw,x,y);
}
void* base_text_delete_hook(void* object,uint64_t flags) {
    sdk_ui::deleting(object);
    return original_base_text_delete(object,flags);
}
void settings_forget(void* page);
void destroy_hook(void* object) {
    settings_forget(object);
    sdk_input::native_forget(object);
    sdk_ui::deleting(object);
    original_destroy(object);
}
void press_hook(void* object, uintptr_t a, uintptr_t b, uintptr_t c) {
    // Native method 18 activates only enabled, hovered buttons. Defer application actions
    // until the next UI update so a callback cannot delete this button during its input method.
    bool clicked = field<uint8_t>(object, 0x90) != 0 && field<uint8_t>(object, 0x1d) != 0;
    original_press(object, a, b, c);
    if (clicked) sdk_ui::pressed(object);
}
bool enable() {
    std::lock_guard lock(init_mutex);
    if (ready.load()) return true;
    if (attempted) return false; // never chain a partially installed detour to itself on retry
    attempted = true;
    std::map<std::string, uintptr_t> functions;
    uintptr_t text_table = native_find_vtable("c_ui_element_text");
    container_table = native_find_vtable("c_ui_element_composite_ext");
    if (!text_table || !container_table) return false;
    for (const auto& sig : kNativeUiSignatures) {
        uintptr_t address = !strcmp(sig.name, "text_delete") ? *reinterpret_cast<const uintptr_t*>(text_table)
                                                           : native_find_pattern(sig.pattern);
        if (!address || !matches(address, sig.pattern)) {
            corelog("native UI unavailable: binding %s changed or is ambiguous", sig.name); return false;
        }
        functions[sig.name] = address;
    }
    // Method 35 must still resize the exact background classes constructed by
    // the native button initializer, not merely exist somewhere in the image.
    for (const auto& entry : {std::pair{"c_ui_element_rectangle_button", "button_resize"},
                             std::pair{"c_ui_element_rounded_rectangle", "rounded_resize"},
                             std::pair{"c_ui_element_rectangle", "rectangle_resize"}}) {
        const auto vtable = native_find_vtable(entry.first);
        if (!vtable || reinterpret_cast<const uintptr_t*>(vtable)[34] != functions[entry.second]) {
            corelog("native UI unavailable: %s resize slot changed", entry.first); return false;
        }
    }
    allocate = reinterpret_cast<Alloc>(relative_call(functions["button_init"] + kUiAllocateCallOffset));
    release = reinterpret_cast<Free>(relative_call(functions["text_delete"] + kUiDeleteCallOffset));
    release_string = reinterpret_cast<StringFree>(relative_call(functions["text_ctor"] + kUiStringReleaseCallOffset));
    if (!allocate || !release || !release_string) return false;
    reserve_string = reinterpret_cast<Reserve>(functions["reserve_string"]);
    container_ctor = reinterpret_cast<Container>(functions["container_ctor"]);
    text_ctor = reinterpret_cast<Text>(functions["text_ctor"]);
    button_ctor = reinterpret_cast<Button>(functions["button_ctor"]);
    attach_child = reinterpret_cast<Attach>(functions["attach"]);
    set_text_native = reinterpret_cast<SetText>(functions["set_text"]);
    set_base_text = reinterpret_cast<SetText>(functions["base_text_set"]);
    layout_text = reinterpret_cast<LayoutText>(functions["layout_text"]);
    resize_button = reinterpret_cast<ResizeButton>(functions["button_resize"]);
    resize_rounded = reinterpret_cast<ResizeButton>(functions["rounded_resize"]);
    // Install only after every binding/layout contract passed. Shared hook chains preserve mods.
    bool okay = core_internal_hook(reinterpret_cast<void*>(functions["update"]), reinterpret_cast<void*>(update_hook),
                                    reinterpret_cast<void**>(&original_update), "SDK native UI update") &&
                core_internal_hook(reinterpret_cast<void*>(functions["text_draw"]),reinterpret_cast<void*>(text_draw_hook),
                                    reinterpret_cast<void**>(&original_text_draw),"SDK static text observation") &&
                core_internal_hook(reinterpret_cast<void*>(functions["base_text_draw"]),reinterpret_cast<void*>(base_text_draw_hook),
                                    reinterpret_cast<void**>(&original_base_text_draw),"SDK base static text observation") &&
                core_internal_hook(reinterpret_cast<void*>(functions["base_text_delete"]),reinterpret_cast<void*>(base_text_delete_hook),
                                    reinterpret_cast<void**>(&original_base_text_delete),"SDK base text lifetime") &&
                core_internal_hook(reinterpret_cast<void*>(functions["destroy"]), reinterpret_cast<void*>(destroy_hook),
                                    reinterpret_cast<void**>(&original_destroy), "SDK native UI destruction") &&
                core_internal_hook(reinterpret_cast<void*>(functions["button_press"]), reinterpret_cast<void*>(press_hook),
                                    reinterpret_cast<void**>(&original_press), "SDK native button activation");
    ready.store(okay);
    return okay;
}
uintptr_t find_selected(const char* pattern, uintptr_t vtable, uint32_t lea_offset) {
    if (!vtable) return 0;
    std::vector<int> bytes;
    for (const char* p = pattern; *p;) {
        if (*p == ' ') { ++p; continue; }
        auto hex = [](char c) { return c <= '9' ? c - '0' : c - 'A' + 10; };
        bytes.push_back(*p == '?' ? -1 : (hex(p[0]) << 4) | hex(p[1])); p += 2;
    }
    if (bytes.size() < lea_offset + 7 || bytes[lea_offset] != 0x48 || bytes[lea_offset + 1] != 0x8d || bytes[lea_offset + 2] != 0x05) return 0;
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const auto* section = IMAGE_FIRST_SECTION(nt);
    uintptr_t found = 0;
    for (unsigned s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++section) {
        if (memcmp(section->Name, ".text", 6) != 0) continue;
        const auto* begin = reinterpret_cast<const uint8_t*>(base + section->VirtualAddress);
        const size_t size = section->Misc.VirtualSize;
        for (size_t at = 0; at + bytes.size() <= size; ++at) {
            size_t i = 0;
            while (i < bytes.size() && (bytes[i] < 0 || begin[at + i] == bytes[i])) ++i;
            if (i != bytes.size()) continue;
            int32_t displacement = 0; memcpy(&displacement, begin + at + lea_offset + 3, 4);
            if (reinterpret_cast<uintptr_t>(begin + at + lea_offset + 7) + displacement != vtable) continue;
            if (found) return 0; // ambiguous
            found = reinterpret_cast<uintptr_t>(begin + at);
        }
    }
    return found;
}
// A binding another mod already detoured (e.g. Physics Fixes' queue sinks hook the selector's item append): its first
// bytes are now a jump, so the exact signature can't match. Accept it only when the function starts with a jump and
// everything after the first 16 bytes still matches, uniquely; calls then go through the other mod's detour, which
// runs the game's function as before.
std::string mask_prologue(const char* pattern) {
    std::string out; int token = 0;
    for (const char* p = pattern; *p;) {
        if (*p == ' ') { ++p; continue; }
        if (!out.empty()) out += ' ';
        out += token++ < 16 ? std::string("??") : std::string(p, 2);
        p += 2;
    }
    return out;
}
uintptr_t find_detoured(const char* pattern) {
    const std::string masked = mask_prologue(pattern);
    const uintptr_t address = native_find_pattern(masked.c_str());
    if (!address || !matches(address, masked.c_str())) return 0;
    const auto* code = reinterpret_cast<const uint8_t*>(address);
    return code[0] == 0xE9 || (code[0] == 0xFF && code[1] == 0x25) ? address : 0;
}
bool load_controls(const char* prefix, std::map<std::string,uintptr_t>& functions) {
    for(const auto& signature:kNativeControlSignatures)if(std::string_view(signature.name).starts_with(prefix)) {
        const NativeControlVtableSelect* select=nullptr;
        for(const auto& s:kNativeControlVtableSelects)if(!strcmp(s.name,signature.name))select=&s;
        auto address=select?find_selected(signature.pattern,native_find_vtable(select->vtable_class),select->lea_offset)
                           :native_find_pattern(signature.pattern);
        if(!select&&(!address||!matches(address,signature.pattern))){
            address=find_detoured(signature.pattern);
            if(address)corelog("native control %s: detoured by another mod, used through its detour",signature.name);
            if(address){functions[signature.name]=address;continue;}
        }
        if(!address||!matches(address,signature.pattern)){corelog("native control unavailable: %s",signature.name);return false;}
        functions[signature.name]=address;
    }
    return true;
}
bool verify_controls(const std::map<std::string,uintptr_t>& functions) {
    for(const auto& call:kNativeControlCalls) {
        auto from=functions.find(call.name);if(from==functions.end())continue;
        auto to=functions.find(call.target);
        if(to==functions.end()||relative_call(from->second+call.offset)!=to->second){corelog("native control unavailable: %s call changed",call.name);return false;}
    }
    for(const auto& slot:kNativeControlSlots) {
        auto function=functions.find(slot.name);if(function==functions.end())continue;
        auto vtable=native_find_vtable(slot.vtable_class);
        if(!vtable||reinterpret_cast<const uintptr_t*>(vtable)[slot.slot]!=function->second){corelog("native control unavailable: %s slot changed",slot.vtable_class);return false;}
    }
    return true;
}
// The photo mode's own Off/On items are localization ids; their English defaults (+0 of each 0x18-byte entry, as the
// signed getter reads them) must still be "Off"/"On", otherwise the toggle uses those literal texts.
bool localization_matches(LocTable table) {
    __try {
        const uint8_t* entries = table();
        if (!entries) return false;
        const char* off = *reinterpret_cast<const char* const*>(entries + uintptr_t(kNamedToggleOffText) * 0x18);
        const char* on = *reinterpret_cast<const char* const*>(entries + uintptr_t(kNamedToggleOnText) * 0x18);
        return off && on && !strcmp(off, "Off") && !strcmp(on, "On");
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool enable_control_locked(uint32_t kind) {
    if(control_tables.contains(kind))return true;
    if(!attempted_controls.insert(kind).second)return false;
    const char* prefix=kind==SWML_UI_CHECKBOX?"checkbox_":kind==SWML_UI_SLIDER?"slider_":kind==SWML_UI_EDITBOX?"edit_":
                       kind==SWML_UI_NAMED_SLIDER?"named_slider_":kind==SWML_UI_NAMED_TOGGLE?"named_toggle_":nullptr;
    const char* type=kind==SWML_UI_CHECKBOX?"c_ui_element_checkbox":kind==SWML_UI_SLIDER?"c_ui_element_slider":kind==SWML_UI_EDITBOX?"c_ui_element_editbox":
                     kind==SWML_UI_NAMED_SLIDER?"c_ui_element_named_slider":kind==SWML_UI_NAMED_TOGGLE?"?$c_ui_element_named_selector@_N":nullptr;
    if(!prefix)return false;
    if(kind==SWML_UI_NAMED_SLIDER&&!enable_control_locked(SWML_UI_SLIDER))return false;
    uintptr_t vtable=native_find_vtable(type);if(!vtable)return false;
    std::map<std::string,uintptr_t> functions;
    if(kind==SWML_UI_NAMED_SLIDER&&!load_controls("slider_",functions))return false;
    if(!load_controls(prefix,functions)||!verify_controls(functions))return false;
    if(kind==SWML_UI_CHECKBOX)checkbox_ctor=reinterpret_cast<Checkbox>(functions["checkbox_ctor"]);
    if(kind==SWML_UI_SLIDER){slider_ctor=reinterpret_cast<Slider>(functions["slider_ctor"]);slider_get=reinterpret_cast<SliderGet>(functions["slider_get"]);slider_set=reinterpret_cast<SliderSet>(functions["slider_set"]);}
    if(kind==SWML_UI_EDITBOX){edit_ctor=reinterpret_cast<Edit>(functions["edit_ctor"]);edit_set=reinterpret_cast<EditSet>(functions["edit_set"]);edit_filter=reinterpret_cast<EditFilter>(functions["edit_filter"]);}
    if(kind==SWML_UI_NAMED_SLIDER)named_slider_ctor=reinterpret_cast<NamedSlider>(functions["named_slider_ctor"]);
    if(kind==SWML_UI_NAMED_TOGGLE){
        named_toggle_ctor=reinterpret_cast<NamedToggle>(functions["named_toggle_ctor"]);
        toggle_item=reinterpret_cast<ToggleItem>(functions["named_toggle_item"]);
        toggle_set_index=reinterpret_cast<SetIndex>(functions["named_toggle_set_index"]);
        loc_get=reinterpret_cast<LocGet>(functions["named_toggle_loc_get"]);
        loc_ok=localization_matches(reinterpret_cast<LocTable>(functions["named_toggle_loc_table"]));
        if(!loc_ok)corelog("native named toggle: the game's Off/On texts moved; using English Off/On");
    }
    control_tables[kind]=vtable;return true;
}
bool enable_control(uint32_t kind) {
    if(!ready.load()&&!enable())return false;
    std::lock_guard lock(init_mutex);
    return enable_control_locked(kind);
}
void temporary_text(TemporaryString& text,const std::string& value) {
    text.value.length=uint32_t(value.size());reserve_string(&text.value,text.value.length+1);
    if(!text.value.data)throw std::bad_alloc();memcpy(text.value.data,value.c_str(),value.size()+1);
}
void* create_control(const swml_ui_control_desc& desc) {
    const auto& r=desc.widget.rect;auto kind=desc.widget.kind;
    if(kind==SWML_UI_CHECKBOX){HeapBlock block(0x78);checkbox_ctor(block.pointer,r.x,r.y,r.width,r.anchor);return block.take();}
    // Formats reaching the backend passed the runtime's bounded single-%f check; NULL keeps the original "%.2f".
    const char* format_text=desc.format?desc.format:"%.2f";
    if(kind==SWML_UI_SLIDER){
        TemporaryString format;temporary_text(format,format_text);
        HeapBlock block(0xa0);slider_ctor(block.pointer,r.x,r.y,r.width,r.height,r.anchor,float(desc.minimum),float(desc.maximum),float(desc.step),&format.value);return block.take();
    }
    if(kind==SWML_UI_NAMED_SLIDER){
        TemporaryString label,format;temporary_text(label,desc.widget.text?desc.widget.text:"");temporary_text(format,format_text);
        HeapBlock block(0x98); // the signed deleting destructor frees 0x98
        named_slider_ctor(block.pointer,r.x,r.y,r.width,r.height,r.anchor,&label.value,float(desc.minimum),float(desc.maximum),float(desc.step),&format.value);
        return block.take();
    }
    if(kind==SWML_UI_NAMED_TOGGLE){
        TemporaryString label;temporary_text(label,desc.widget.text?desc.widget.text:"");
        // Action id 0: the arrows' point buttons queue their action only when it is nonzero (signed press/release),
        // as the photo mode's own "Override Time" row does; the value is polled instead.
        HeapBlock block(0x80);named_toggle_ctor(block.pointer,r.x,r.y,r.width,r.height,r.anchor,&label.value,0);return block.take();
    }
    if(kind==SWML_UI_EDITBOX){
        auto value=swml_json::parse(desc.value_json);TemporaryString initial;temporary_text(initial,value.string());
        HeapBlock block(0x80);edit_ctor(block.pointer,r.x,r.y,r.width,r.height,r.anchor,&initial.value,0);return block.take();
    }
    return nullptr;
}
uint32_t control_kind(void* p) {
    auto vtable=*static_cast<uintptr_t*>(p);
    for(const auto& [kind,table]:control_tables)if(vtable==table)return kind;
    return 0;
}
void* toggle_selector(void* p) { return field<void*>(p,0x78); }
int toggle_index(void* selector,bool wanted) {
    if(!selector)return -1;
    const auto* values=field<uint8_t*>(selector,0x60);
    const auto capacity=field<uint32_t>(selector,0x68),head=field<uint32_t>(selector,0x6c),count=field<uint32_t>(selector,0x70);
    if(!values||count!=2||field<uint32_t>(selector,0x90)!=2||capacity<count)return -1;
    for(uint32_t i=0;i<count;++i)if((values[(uint64_t(head)+i)%capacity]!=0)==wanted)return int(i);
    return -1;
}
int toggle_value(void* selector) {
    if(!selector)return -1;
    const auto index=field<uint32_t>(selector,0x94);
    const auto* values=field<uint8_t*>(selector,0x60);
    const auto capacity=field<uint32_t>(selector,0x68),head=field<uint32_t>(selector,0x6c),count=field<uint32_t>(selector,0x70);
    if(!values||count!=2||field<uint32_t>(selector,0x90)!=2||capacity<count||index>=count)return -1;
    return values[(uint64_t(head)+index)%capacity]!=0;
}
int control_value(void* p,std::string& previous) {
    std::string value;auto kind=control_kind(p);
    if(kind==SWML_UI_CHECKBOX)value=field<uint8_t>(p,0x70)?"true":"false";
    else if(kind==SWML_UI_SLIDER||kind==SWML_UI_NAMED_SLIDER){
        void* slider=kind==SWML_UI_SLIDER?p:field<void*>(p,0x90);if(!slider)return -1;
        char buffer[64];auto converted=std::to_chars(buffer,buffer+sizeof(buffer),slider_get(slider));if(converted.ec!=std::errc{})return -1;value.assign(buffer,converted.ptr);
    }else if(kind==SWML_UI_NAMED_TOGGLE){
        const int current=toggle_value(toggle_selector(p));if(current<0)return -1;value=current?"true":"false";
    }else if(kind==SWML_UI_EDITBOX){
        void* child=field<void*>(p,0x78);if(!child)return -1;
        const auto& text=field<String>(child,0xb8);
        if(text.length>4096||!text.data||text.length>=text.capacity)return -1;
        if(previous.size()==text.length&&memcmp(previous.data(),text.data,text.length)==0)return 0;
        if(!swml_json::valid_utf8(std::string_view(text.data,text.length)))return -1;
        previous.assign(text.data,text.length);return 1;
    }else return -1;
    if(previous==value)return 0;previous=std::move(value);return 1;
}
void control_set(void* p,const std::string& value,uintptr_t game) {
    auto kind=control_kind(p);
    if(kind==SWML_UI_CHECKBOX)field<uint8_t>(p,0x70)=value=="true"?1:0;
    else if(kind==SWML_UI_SLIDER||kind==SWML_UI_NAMED_SLIDER){
        float number=0;auto converted=std::from_chars(value.data(),value.data()+value.size(),number);if(converted.ec!=std::errc{})throw std::runtime_error("invalid slider value");
        void* slider=kind==SWML_UI_SLIDER?p:field<void*>(p,0x90);if(!slider)throw NativeLayoutChanged{};
        slider_set(slider,game,number);
    }
    else if(kind==SWML_UI_NAMED_TOGGLE){
        void* selector=toggle_selector(p);const int index=toggle_index(selector,value=="true");if(index<0)throw NativeLayoutChanged{};
        toggle_set_index(selector,uint32_t(index));
    }
    else if(kind==SWML_UI_EDITBOX){TemporaryString text;temporary_text(text,value);edit_set(p,game,&text.value);}
}
bool is_a(void* p, const char* name);
std::vector<void*> children(void* p);
unsigned scale_row_text(void* p,float scale,uintptr_t game,unsigned depth=0) {
    if(depth>4)return 0;
    unsigned scaled=0;
    for(void* child:children(p)) {
        if(is_a(child,"c_ui_element_text")){
            float& glyph=field<float>(child,0x70);
            if(glyph>0&&glyph<0.01f){glyph*=scale;layout_text(child,game);++scaled;}
        }else scaled+=scale_row_text(child,scale,game,depth+1);
    }
    if(!depth&&!scaled){static bool once=false;if(!once){once=true;corelog("native control text_scale: no text found in the row");}}
    return scaled;
}
void control_configure(void* p,const swml_ui_control_desc& desc,uintptr_t game) {
    const bool rescale=desc.text_scale!=0&&desc.text_scale!=1;
    if(desc.widget.kind==SWML_UI_NAMED_SLIDER){
        if(!field<void*>(p,0x90)||!native_object_is_a(field<void*>(p,0x90),"c_ui_element_slider"))throw NativeLayoutChanged{};
        if(rescale)scale_row_text(p,desc.text_scale,game);
        return;
    }
    if(desc.widget.kind==SWML_UI_NAMED_TOGGLE){
        void* selector=toggle_selector(p);
        if(!selector||!native_object_is_a(selector,"?$c_ui_element_selector@_N")||field<uint32_t>(selector,0x90)!=0)throw NativeLayoutChanged{};
        for(uint8_t item=0;item<2;++item){ // Off (false) then On (true), as the photo mode adds them
            TemporaryString text;
            if(loc_ok)loc_get(&text.value,int32_t(item?kNamedToggleOnText:kNamedToggleOffText));
            else temporary_text(text,item?"On":"Off");
            if(!text.value.data)throw std::bad_alloc();
            toggle_item(selector,game,item,&text.value); // consumes the text
        }
        if(rescale)scale_row_text(p,desc.text_scale,game);
        return;
    }
    if(desc.widget.kind!=SWML_UI_EDITBOX)return;
    std::string allowed;
    if(desc.allowed_characters)allowed=desc.allowed_characters;
    else for(char c=32;c<127;++c)allowed+=c;
    TemporaryString text;temporary_text(text,allowed);edit_filter(p,&text.value);
    field<uint32_t>(field<void*>(p,0x78),0xcc)=desc.max_characters?desc.max_characters:255;
}
uintptr_t table(void* p) { return field<uintptr_t>(p, 0); }
bool is_a(void* p, const char* name) { return native_object_is_a(p, name); }
std::vector<void*> children(void* p) {
    std::vector<void*> result;
    if (!is_a(p, "mm_ui_element_composite")) return result;
    const auto& r = field<Ring>(p, 0x30);
    if (!r.count) return result;
    if (!r.data || !r.capacity || r.count > r.capacity || r.count > 4096) return result;
    result.reserve(r.count);
    for (uint32_t i = 0; i < r.count; ++i) result.push_back(r.data[(uint64_t(r.head) + i) % r.capacity]);
    return result;
}
void* create(const swml_ui_desc& d) {
    const auto& r = d.rect;
    if (d.kind == SWML_UI_CONTAINER) {
        HeapBlock block(0x58); void* p = block.pointer; container_ctor(p, r.x, r.y, r.width, r.height, r.anchor, 0);
        field<uintptr_t>(p, 0) = container_table; field<uintptr_t>(p, 0x50) = 0;
        return block.take();
    }
    if (d.kind == SWML_UI_LABEL) {
        TemporaryString temporary; auto& text = temporary.value; const char* value = d.text ? d.text : "";
        text.length = static_cast<uint32_t>(strlen(value));
        reserve_string(&text, text.length + 1); if (!text.data) return nullptr;
        memcpy(text.data, value, size_t(text.length) + 1);
        // The constructor consumes/frees the temporary GAME-heap string. Never pass a literal here.
        HeapBlock block(0xc8);
        construct_native_text(text_ctor, block.pointer, d, &text);
        return block.take();
    }
    if (d.kind == SWML_UI_BUTTON) {
        HeapBlock block(0xc8);
        button_ctor(block.pointer, r.x, r.y, r.width, r.height, r.anchor, 0, d.background, d.hover, d.pressed, 1);
        return block.take();
    }
    return nullptr;
}
void unlisten(void* parent, void* child) {
    if (is_a(parent, "c_ui_element_composite_ext") || !is_a(child, "c_ui_element_composite_ext")) return;
    if (matches(reinterpret_cast<const uintptr_t*>(table(child))[29], "48 89 51 50 C3") && field<void*>(child, 0x50) == parent)
        field<void*>(child, 0x50) = nullptr;
}
void attach(void* parent, uintptr_t game, void* child, const swml_ui_desc& d) {
    attach_child(parent, game, child);
    unlisten(parent, child);
    if (d.kind == SWML_UI_BUTTON) {
        auto label = d; label.kind = SWML_UI_LABEL;
        label.rect = {0, 0, d.rect.width, d.rect.height, SWML_UI_CENTER};
        void* caption = create(label); if (!caption) throw std::bad_alloc();
        attach_child(child, game, caption);
    }
}
void erase(void* object, uintptr_t game, void* known_parent) {
    void* parent = field<void*>(object, 0x20);
    // Native attachment inserts into the ring before initialization sets the parent field.
    if (!parent) parent = known_parent;
    if (parent) {
        auto& r = field<Ring>(parent, 0x30);
        if (!r.capacity || r.count > r.capacity || r.count > 4096) return;
        for (uint32_t i = 0; i < r.count; ++i) if (r.data[(uint64_t(r.head) + i) % r.capacity] == object) {
            for (uint32_t j = i; j + 1 < r.count; ++j)
                r.data[(uint64_t(r.head) + j) % r.capacity] = r.data[(uint64_t(r.head) + j + 1) % r.capacity];
            r.data[(uint64_t(r.head) + r.count - 1) % r.capacity] = nullptr; --r.count; break;
        }
    }
    // Native teardown clears descendant focus/hover and releases native render geometry.
    if (field<void*>(reinterpret_cast<void*>(game), 0x188) == object) field<void*>(reinterpret_cast<void*>(game), 0x188) = nullptr;
    if (field<void*>(reinterpret_cast<void*>(game), 0x190) == object) field<void*>(reinterpret_cast<void*>(game), 0x190) = nullptr;
    auto* v = reinterpret_cast<uintptr_t*>(table(object));
    reinterpret_cast<void(*)(void*, uintptr_t)>(v[2])(object, game);
    reinterpret_cast<void(*)(void*, uint32_t)>(v[0])(object, 1);
}
using SettingsAction = void(*)(void* view, uintptr_t, uintptr_t, uintptr_t);
using SettingsChanged = uint8_t(*)(void* view, uintptr_t settings);
SettingsAction original_settings_save, original_settings_reset, original_settings_show;
SettingsChanged original_settings_changed;
uintptr_t settings_general = 0, settings_view = 0;
std::atomic<bool> settings_events_ready{false};
std::mutex settings_events_mutex;
std::map<void*, SettingsPageEvents> settings_events;
std::map<void*, std::set<const void*>> settings_pending; // General page -> owners with unsaved rows there
uint64_t settings_serial = 0;
void* settings_general_page(void* view, bool& open) {
    open = false;
    if (!view || *static_cast<uintptr_t*>(view) != settings_view) return nullptr;
    for (auto* page : children(view)) if (page && *static_cast<uintptr_t*>(page) == settings_general) {
        open = field<uint8_t>(page, 0x5a) != 0;
        return page;
    }
    return nullptr;
}
void settings_record(void* page, uint64_t SettingsPageEvents::*which) {
    if (!page) return;
    std::lock_guard lock(settings_events_mutex);
    settings_events[page].*which = ++settings_serial;
}
void settings_save_hook(void* view, uintptr_t a, uintptr_t b, uintptr_t c) {
    bool open = false; void* page = settings_general_page(view, open);
    original_settings_save(view, a, b, c);
    if (open) settings_record(page, &SettingsPageEvents::saved);
}
void settings_reset_hook(void* view, uintptr_t a, uintptr_t b, uintptr_t c) {
    bool open = false; void* page = settings_general_page(view, open);
    original_settings_reset(view, a, b, c);
    if (open) settings_record(page, &SettingsPageEvents::reset);
}
void settings_show_hook(void* view, uintptr_t a, uintptr_t b, uintptr_t show) {
    const bool opening = view && uint8_t(show) != 0 && field<uint8_t>(view, 0x5c) == 0;
    bool open = false; void* page = opening ? settings_general_page(view, open) : nullptr;
    original_settings_show(view, a, b, show);
    settings_record(page, &SettingsPageEvents::opened);
}
uint8_t settings_changed_hook(void* view, uintptr_t settings) {
    const uint8_t changed = original_settings_changed(view, settings);
    if (changed || !view || field<uint8_t>(view, 0x5c) == 0) return changed;
    bool open = false; void* page = settings_general_page(view, open);
    if (!open) return changed;
    std::lock_guard lock(settings_events_mutex);
    auto found = settings_pending.find(page);
    return found != settings_pending.end() && !found->second.empty() ? 1 : changed;
}
void settings_forget(void* page) {
    std::lock_guard lock(settings_events_mutex);
    settings_events.erase(page); settings_pending.erase(page);
}
bool enable_settings_events() {
    std::map<std::string, uintptr_t> functions;
    if (!load_controls("menu_settings_", functions)) {
        corelog("settings rows save immediately: the settings view's Apply/Save, Reset or open changed");
        return false;
    }
    return core_internal_hook(reinterpret_cast<void*>(functions["menu_settings_save"]), reinterpret_cast<void*>(settings_save_hook),
                              reinterpret_cast<void**>(&original_settings_save), "settings view Apply/Save") &&
           core_internal_hook(reinterpret_cast<void*>(functions["menu_settings_reset"]), reinterpret_cast<void*>(settings_reset_hook),
                              reinterpret_cast<void**>(&original_settings_reset), "settings view Reset") &&
           core_internal_hook(reinterpret_cast<void*>(functions["menu_settings_show"]), reinterpret_cast<void*>(settings_show_hook),
                              reinterpret_cast<void**>(&original_settings_show), "settings view open") &&
           core_internal_hook(reinterpret_cast<void*>(functions["menu_settings_changed"]), reinterpret_cast<void*>(settings_changed_hook),
                              reinterpret_cast<void**>(&original_settings_changed), "settings view unsaved edits");
}
bool settings_page_active(void* page, bool& active) {
    static std::once_flag once;
    static bool supported = false;
    static uintptr_t general = 0, view = 0;
    std::call_once(once, [] {
        std::map<std::string, uintptr_t> functions;
        general = native_find_vtable("general_tab@c_ui_main_menu_settings_view");
        view = native_find_vtable("c_ui_main_menu_settings_view");
        supported = general && view && load_controls("settings_", functions) && verify_controls(functions);
        settings_general = general; settings_view = view;
        if (supported) settings_events_ready.store(enable_settings_events());
    });
    if (!supported || *static_cast<uintptr_t*>(page) != general) return false;
    void* parent = field<void*>(page, 0x20);
    if (!parent || *static_cast<uintptr_t*>(parent) != view) return false;
    // Both active flags are literal displacements in the signed update methods; parent linkage is signed by attach.
    active = field<uint8_t>(page, 0x5a) != 0 && field<uint8_t>(page, 0x1c) != 0 &&
             field<uint8_t>(parent, 0x5c) != 0 && field<uint8_t>(parent, 0x1c) != 0;
    return true;
}
bool settings_page_events(void* page, SettingsPageEvents& out) {
    bool active = false;
    if (!settings_page_active(page, active) || !settings_events_ready.load()) return false;
    std::lock_guard lock(settings_events_mutex);
    auto found = settings_events.find(page);
    out = found == settings_events.end() ? SettingsPageEvents{} : found->second;
    return true;
}
bool settings_page_pending(void* page, const void* owner, bool pending) {
    bool active = false;
    if (!settings_page_active(page, active) || !settings_events_ready.load()) return false;
    std::lock_guard lock(settings_events_mutex);
    if (pending) settings_pending[page].insert(owner);
    else if (auto found = settings_pending.find(page); found != settings_pending.end()) {
        found->second.erase(owner);
        if (found->second.empty()) settings_pending.erase(found);
    }
    return true;
}
swml_ui_info inspect(void* p) {
    swml_ui_info info{}; info.size = sizeof(info);
    info.kind = (is_a(p, "c_ui_element_text") || is_a(p,"mm_ui_element_text")) ? SWML_UI_LABEL :
                is_a(p, "c_ui_element_rectangle_button") ? SWML_UI_BUTTON : SWML_UI_CONTAINER;
    if(auto kind=control_kind(p))info.kind=kind;
    info.rect = {field<float>(p, 8), field<float>(p, 12), field<float>(p, 16), field<float>(p, 20), field<uint32_t>(p, 24)};
    info.visible = field<uint8_t>(p, 0x1c) != 0;
    info.enabled = info.kind == SWML_UI_BUTTON ? field<uint8_t>(p, 0x90) != 0 : 1;
    return info;
}
void rect(void* p, const swml_ui_rect& r, uintptr_t game) {
    if (is_a(p, "c_ui_element_rounded_rectangle")) {
        resize_rounded(p, game, r.width, r.height);
        field<float>(p, 8) = r.x; field<float>(p, 12) = r.y; field<uint32_t>(p, 24) = r.anchor;
        return;
    }
    const bool button = is_a(p, "c_ui_element_rectangle_button");
    if (button) resize_native_button(resize_button, p, game, field<float>(p, 16), field<float>(p, 20), r.width, r.height);
    field<float>(p, 8) = r.x; field<float>(p, 12) = r.y;
    field<float>(p, 16) = r.width; field<float>(p, 20) = r.height; field<uint32_t>(p, 24) = r.anchor;
    if (is_a(p, "c_ui_element_text")) layout_text(p, game);
    // The button's caption is an ordinary native child and follows its parent dimensions.
    else if (button)
        for (auto* child : children(p)) if (is_a(child, "c_ui_element_text")) {
            field<float>(child, 16) = r.width; field<float>(child, 20) = r.height; layout_text(child, game);
        }
}
void visible(void* p, bool value) { field<uint8_t>(p, 0x1c) = value; }
void enabled(void* p, bool value, uintptr_t game) {
    if (is_a(p, "c_ui_element_rectangle_button")) {
        // The native setter reapplies the button's alpha through method 30, and that writes the
        // visibility flag: disabling a hidden button would show it. Enabling must not change it.
        const auto shown = field<uint8_t>(p, 0x1c);
        auto* v = reinterpret_cast<uintptr_t*>(table(p));
        reinterpret_cast<void(*)(void*, uintptr_t, uint8_t)>(v[37])(p, game, value);
        field<uint8_t>(p, 0x1c) = shown;
    }
}
void* text_target(void* p) {
    if (is_a(p,"mm_ui_element_text")) return p;
    if (is_a(p, "c_ui_element_text")) return p;
    if (is_a(p, "c_ui_element_rectangle_button"))
        for (auto* child : children(p)) if (is_a(child, "c_ui_element_text")) return child;
    return nullptr;
}
bool get_text(void* p, std::string& out) {
    p = text_target(p); if (!p) return false;
    auto& s = field<String>(p, is_a(p,"mm_ui_element_text")?0x78:0x58);
    if (s.length > 16384 || (s.length && !s.data)) return false;
    out.assign(s.data ? s.data : "", s.length); return true;
}
void set_text(void* p, const std::string& value, uintptr_t game) {
    p = text_target(p); if (!p) return;
    String text{const_cast<char*>(value.c_str()), static_cast<uint32_t>(value.size()), static_cast<uint32_t>(value.size() + 1)};
    (is_a(p,"mm_ui_element_text")?set_base_text:set_text_native)(p, game, &text); // native setter copies and rebuilds geometry
}
bool text_styles(void* p, const uint32_t* colors, int count) {
    if (!is_a(p, "mm_ui_element_text") || count < 0 || count > 3) return false;
    auto* styles = reinterpret_cast<uint8_t*>(p) + 0x60;
    for (int n = 0; n < 4; ++n) if (styles[5 * n + 4] > 1) return false; // not the layout we know: leave it alone
    for (int n = 1; n <= count; ++n) memcpy(styles + 5 * n, &colors[n - 1], sizeof(uint32_t));
    return true;
}
const NativeUiBackend backend{enable, native_find_vtable, table, is_a, children, create, attach, erase,
                               inspect, rect, visible, enabled, get_text, set_text,
                               enable_control,create_control,control_value,control_set,control_configure,text_styles,settings_page_active,
                               settings_page_events,settings_page_pending};
}
const NativeUiBackend& native_ui_backend() { return backend; }
