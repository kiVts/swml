#pragma once
#include "swml_v4.h"
const swml_api_v4* core_v4_api();
bool core_v4_attach(swml_mod*);
void core_v4_drop(swml_mod*);
// Capability bits a client-only part reports once it is live (the scene render event).
void core_v4_add_capabilities(uint64_t bits);
