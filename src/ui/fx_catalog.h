#pragma once
// Names, taglines and categories of the effects the library offers.
#include "app.h"
#include <imgui.h>
#include <span>

struct FxInfo { FXType type; const char* name; const char* tagline; const char* category; };
std::span<const FxInfo> fx_catalog();           // video effects and color looks
std::span<const char* const> fx_categories();   // display order
std::span<const FxInfo> audio_fx_catalog();
