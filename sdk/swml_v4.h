/* SDK 4: versioned C ABI. Every returned text buffer uses UTF-8 and needed
 * includes its terminating NUL. JSON operations use the documented bounded
 * schema subset; see V4.md. No C++ object crosses this boundary. */
#ifndef SWML_V4_H
#define SWML_V4_H
#include "swml_v3.h"
#ifdef __cplusplus
extern "C" {
#endif
#define SWML_V4_VERSION 1u
enum { SWML_APPLIED_WITHOUT_EVENT = 2 };
enum { SWML_RECOVERED_BACKUP = 3 };
enum { SWML_CORRUPT = -10 };
enum {
    SWML_V4_CAP_SETTINGS = 1ull << 0, SWML_V4_CAP_TRANSLATIONS = 1ull << 1,
    SWML_V4_CAP_REGISTRIES = 1ull << 2, SWML_V4_CAP_ASSETS = 1ull << 3,
    SWML_V4_CAP_DIAGNOSTICS = 1ull << 4, SWML_V4_CAP_NATIVE_CONTROLS = 1ull << 5,
    SWML_V4_CAP_CONTEXT = 1ull << 6, SWML_V4_CAP_WORLD_STORAGE = 1ull << 7, SWML_V4_CAP_INPUT = 1ull << 8,
    /* swml_action_desc native_label/native_after rows in Settings > Controls and the
     * SWML_INPUT_ROOT_GAMEPLAY root. Clear on servers and when the game code changed. */
    SWML_V4_CAP_INPUT_NATIVE_ROWS = 1ull << 9
};
enum { SWML_INPUT_PRESS=1, SWML_INPUT_RELEASE=2, SWML_INPUT_HELD=3 };
enum { SWML_KEY_CTRL=1, SWML_KEY_SHIFT=2, SWML_KEY_ALT=4, SWML_KEY_SUPER=8 };
typedef struct swml_action_desc {
    uint32_t size;
    const char* name; /* owner namespace, e.g. frontier.inventory */
    const char* native_root_class; /* native UI context, not global desktop keys */
    uint32_t key, modifiers, repeat_ms; /* Windows virtual key; repeat=0 disables held events */
    /* Appended (SWML_V4_CAP_INPUT_NATIVE_ROWS); cores accept the shorter
     * SWML_ACTION_DESC_V1_SIZE desc too. Both NULL: no Controls row. */
    const char* native_label; /* UTF-8 row label in Settings > Controls */
    const char* native_after; /* game action of the vanilla row it follows, e.g. "action_return_to_workbench" */
} swml_action_desc;
#define SWML_ACTION_DESC_V1_SIZE 40u /* size..repeat_ms (x64) */
/* native_root_class value: the keys the game's own gameplay bindings receive (its simulation
 * key dispatch: on foot, seated, noclip, photo mode); not with the pause menu open, while a
 * game UI consumes the key or a text box has focus. See V4.md. */
#define SWML_INPUT_ROOT_GAMEPLAY "swml.gameplay"
typedef struct swml_action_event {
    uint32_t size, phase, key, modifiers;
    swml_handle action;
    uint64_t input_generation; /* input focus/context generation, not a world identity */
} swml_action_event;
enum { SWML_CONTEXT_MODE=1, SWML_CONTEXT_WORLD_ID=2, SWML_CONTEXT_ROLE=4, SWML_CONTEXT_TIME=8, SWML_CONTEXT_SAVE_EPOCH=16 };
enum { SWML_ROLE_UNKNOWN=0, SWML_ROLE_HOST=1, SWML_ROLE_CLIENT=2, SWML_ROLE_LOCAL=3 };
typedef struct swml_world_context {
    uint32_t size, fields, mode_preview, role;
    uint8_t world_id[16];
    uint64_t generation, revision, simulation_ms, save_epoch;
    char mode[48];
} swml_world_context;
enum { SWML_UI_CHECKBOX = 4, SWML_UI_SLIDER = 5, SWML_UI_EDITBOX = 6, SWML_UI_CHANGE = 5 };
/* With SWML_V4_CAP_UI_NAMED_CONTROLS: the game's own labelled rows (photo mode style).
 * NAMED_SLIDER: label = widget.text, range minimum/maximum/step, number value, value text from format.
 * NAMED_TOGGLE: label = widget.text, the game's Off/On selector, bool value. */
enum { SWML_UI_NAMED_SLIDER = 7, SWML_UI_NAMED_TOGGLE = 8 };
/* NAMED_SLIDER/NAMED_TOGGLE kinds and swml_ui_control_desc.format are accepted. */
enum { SWML_V4_CAP_UI_NAMED_CONTROLS = 1ull << 10 };
/* swml_ui_control_desc.text_scale is honoured for NAMED_SLIDER / NAMED_TOGGLE. */
enum { SWML_V4_CAP_UI_TEXT_SCALE = 1ull << 13 };
/* ui_settings_page_active is supported; each native page binding still fails closed. */
enum { SWML_V4_CAP_UI_SETTINGS_PAGES = 1ull << 14 };
/* swml.render.scene is sent (client only; clear on servers and when the game's render code changed). */
enum { SWML_V4_CAP_RENDER_SCENE = 1ull << 15 };
/* swml.render.scene, render lane, subscribe through v2: the main 3D view's HDR image just before the game tonemaps
 * it (and adds bloom); the HUD and every UI are drawn later. Not sent for vehicle camera screens. A subscriber may
 * draw into color_framebuffer (color_texture, linear HDR RGBA16F, is its colour attachment 0) and read depth_texture.
 * The game writes logarithmic depth (rom/graphics/shaders/depth_utils.glslh, gl_FragDepth): a sample d in [0,1] is
 * the distance z = (pow(far_plane * depth_log_c + 1, d) - 1) / depth_log_c metres along the view axis (1 = sky).
 * The core reads those constants from the game's shader at start and leaves the event off if they don't parse or
 * don't match the camera's far plane. near_plane is the projection's near plane. The core saves and restores
 * the GL state around the event: framebuffers, draw/read buffer, viewport, program, VAO, array/pixel buffers,
 * texture and sampler bindings of units 0-7, the active unit, depth/colour masks, blend and the enable flags. Other
 * state a pass changes it must put back itself. GL names change when the window or settings do: never keep them. */
typedef struct swml_render_scene {
    uint32_t size; /* sizeof(swml_render_scene); later fields are appended */
    uint32_t width, height;
    uint32_t color_texture, color_framebuffer, depth_texture;
    float near_plane, far_plane;
    float depth_log_c; /* the logarithmic depth's constant (see above) */
} swml_render_scene;
/* hud_hide / notify work on this game build (client only; clear on servers and when the game code changed). */
enum { SWML_V4_CAP_HUD_HIDE = 1ull << 11, SWML_V4_CAP_NOTIFY = 1ull << 12 };
/* notify type: the game's notification styles 0..11 (colour, icon), see V4.md. 7 = network_info (blue, network
 * icon), a neutral local message. Others: 0 new_mission, 1 new_mission_critical, 2/3 failed_mission(_critical),
 * 4 complete_mission, 5 network_connect, 6 network_disconnect, 8 chat_message, 9 rewards,
 * 10 network_info_critical, 11 research_complete. */
enum { SWML_NOTIFY_INFO = 7 };
typedef struct swml_ui_control_desc {
    uint32_t size;
    swml_ui_desc widget;
    double minimum, maximum, step;
    const char* value_json; /* bool, number or string according to widget.kind */
    const char* allowed_characters; /* editbox native input filter; NULL uses printable ASCII */
    uint32_t max_characters; /* 1..4096; zero selects 255 */
    /* Appended (needs SWML_V4_CAP_UI_NAMED_CONTROLS; older cores ignore it). SLIDER/NAMED_SLIDER value text:
     * optional literal ASCII around exactly one %f, %Nf, %.Pf or %N.Pf (N, P one digit, P <= 6), at most 32
     * bytes; anything else is SWML_INVALID. NULL selects "%.2f". */
    const char* format;
    /* Appended (needs SWML_V4_CAP_UI_TEXT_SCALE; older cores ignore it). NAMED_SLIDER/NAMED_TOGGLE: size of the
     * row's text relative to the game's own, 0.5..1.5; 0 or 1 keeps the game's size. Anything else is SWML_INVALID,
     * as is a nonzero value on other kinds. */
    float text_scale;
} swml_ui_control_desc;
/* Size of the descriptor before format was appended; descriptors of this size keep working unchanged. */
#define SWML_UI_CONTROL_DESC_BASE_SIZE ((uint32_t)offsetof(swml_ui_control_desc, format))
typedef struct swml_v4_stats {
    uint32_t size, settings, registries, entries, languages;
    uint64_t owned_bytes, profiled_callbacks, callback_nanoseconds, longest_callback_nanoseconds;
} swml_v4_stats;
struct swml_api_v4 {
    uint32_t version, size;
    uint64_t (*capabilities)(void);
    swml_result (*settings_register)(swml_mod*, const char* schema_json);
    swml_result (*settings_schema)(swml_mod*, char* out, uint32_t capacity, uint32_t* needed);
    swml_result (*setting_get)(swml_mod*, const char* id, char* out_json, uint32_t capacity, uint32_t* needed);
    swml_result (*setting_set)(swml_mod*, const char* id, const char* value_json);
    swml_result (*settings_reload)(swml_mod*);
    swml_result (*translations_register)(swml_mod*, const char* locale, const char* table_json);
    swml_result (*translate)(swml_mod*, const char* locale, const char* key, const char* arguments_json,
                             char* out, uint32_t capacity, uint32_t* needed);
    swml_result (*registry_define)(swml_mod*, const char* name, uint32_t version, const char* schema_json);
    swml_result (*registry_put)(swml_mod*, const char* registry, const char* id, const char* scope, const char* value_json);
    swml_result (*registry_get)(swml_mod*, const char* registry, const char* id, const char* scope,
                                char* out_json, uint32_t capacity, uint32_t* needed);
    swml_result (*registry_list)(swml_mod*, const char* registry, const char* scope,
                                 char* out_json, uint32_t capacity, uint32_t* needed);
    swml_result (*asset_read)(swml_mod*, const char* relative_path, void* out, uint32_t capacity, uint32_t* needed);
    swml_result (*log_threshold)(swml_mod*, uint32_t level);
    int (*log_enabled)(swml_mod*, uint32_t level);
    swml_result (*profile_callbacks)(swml_mod*, int enabled);
    swml_result (*stats)(swml_mod*, swml_v4_stats*);
    swml_result (*ui_control_create)(swml_mod*, swml_ui_handle parent, const swml_ui_control_desc*, swml_ui_handle*);
    swml_result (*ui_value_get)(swml_mod*, swml_ui_handle, char* out_json, uint32_t capacity, uint32_t* needed);
    swml_result (*ui_value_set)(swml_mod*, swml_ui_handle, const char* value_json);
    /* Native-provider contract: providers claim disjoint fields. Ordinary mods
     * query required fields; missing native evidence returns UNAVAILABLE. */
    swml_result (*context_bind)(swml_mod*, uint32_t fields, swml_handle* provider);
    swml_result (*context_update)(swml_mod*, swml_handle provider, const swml_world_context*);
    swml_result (*context_get)(swml_mod*, uint32_t required_fields, swml_world_context*);
    /* Host-owned per-world sidecars with schema and checksum/backup recovery.
     * NOT an atomic transaction with a native Stormworks world save. */
    swml_result (*world_data_read)(swml_mod*, uint64_t generation, const char* name, uint32_t expected_schema,
                                   uint32_t* stored_schema, void* out, uint32_t capacity, uint32_t* needed);
    swml_result (*world_data_write)(swml_mod*, uint64_t generation, const char* name, uint32_t schema,
                                    const void* data, uint32_t size);
    swml_result (*action_register)(swml_mod*, const swml_action_desc*, swml_callback, void*, swml_handle*);
    swml_result (*action_rebind)(swml_mod*, swml_handle, const char* chord);
    swml_result (*action_cancel)(swml_mod*, swml_handle);
    swml_result (*action_list)(swml_mod*, char* out_json, uint32_t capacity, uint32_t* needed);
    /* Appended after the 4.0 table (check SWML_V4_HAS_HUD / SWML_V4_HAS_NOTIFY, then the capability bit).
     * hud_hide: per-owner request; the gameplay HUD is hidden while at least one mod asks, notifications stay.
     * notify: copies and queues a native HUD notification (any thread); see V4.md. */
    swml_result (*hud_hide)(swml_mod*, int hidden);
    swml_result (*notify)(swml_mod*, const char* title, const char* message, uint32_t type);
    /* Appended: Settings > General and its parent settings view are both active (not fading out/closed).
     * Requires a native UI callback for page's watch. Changed/unknown native pages return UNAVAILABLE. */
    swml_result (*ui_settings_page_active)(swml_mod*, swml_ui_handle page, int* active);
};
/* Size of the 4.0 table; a core reporting this size has no member after action_list. */
#define SWML_V4_BASE_SIZE ((uint32_t)offsetof(swml_api_v4, hud_hide))
#define SWML_V4_HAS_HUD(api) ((api) && (api)->size >= offsetof(swml_api_v4, hud_hide) + sizeof(void*) && (api)->hud_hide)
#define SWML_V4_HAS_NOTIFY(api) ((api) && (api)->size >= offsetof(swml_api_v4, notify) + sizeof(void*) && (api)->notify)
#define SWML_V4_HAS_SETTINGS_PAGES(api) ((api) && (api)->size >= offsetof(swml_api_v4, ui_settings_page_active) + sizeof(void*) && (api)->ui_settings_page_active)
static inline const swml_api_v4* swml_get_v4(const swml_api* api) {
    return SWML_API_HAS_V4(api) && api->v4->version >= SWML_V4_VERSION &&
        api->v4->size >= SWML_V4_BASE_SIZE ? api->v4 : NULL;
}
#ifdef __cplusplus
}
#endif
#endif
