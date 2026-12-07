#pragma once
// Client-only native side of SDK action rows in Settings > Controls and of the SWML_INPUT_ROOT_GAMEPLAY root.
// Called by sdk_input through NativeInputBackend (input_runtime.h); calls back sdk_input::native_row_applied and
// sdk_input::gameplay_key without holding its own lock.
#include "input_bindings.h"
#include "swml_v2.h"
#include <cstdint>

namespace native_keybinds {
bool available();               // every signature resolved on this build (client only); cached
bool gameplay_enable();         // installs the simulation key/mouse dispatch observers
bool row_add(swml_handle action, const char* label, const char* after, swml_input::Binding current,
             swml_input::Binding defaults);
void row_set(swml_handle action, swml_input::Binding current);
void row_remove(swml_handle action);
}
