// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// SHIM for the media player's src/ui/TransportUI.h. The copied ui/ImGuiLayer.cpp
// and ui/Icons.cpp include it, but only for the UI style and the type scale (the
// fonts ImGuiLayer rasterizes); the player's transport bar itself is not part of
// the model viewer. This header declares exactly that subset, with the original
// names and signatures, and transport_ui_shim.cpp defines it (the bodies are the
// player's, copied).
#pragma once

#include "imgui.h"

namespace mp::ui {

// The player's "dark glass" look. `metricScale` is 1.0 on desktop, ~1.6 on touch: it
// scales padding, grab sizes and the UI font size only.
void ApplyMediaPlayerStyle(float metricScale = 1.0f);

// The UI font size in HUD pixels for that metricScale, times the UI scale and the
// system font scale (UiScale.h), rounded up.
float UiFontPx(float metricScale = 1.0f);

// The 2D/3D switch's knob label: a size up from UiFontPx (ImGuiLayer bakes it).
float SwitchFontPx(float metricScale = 1.0f);
inline ImFont* g_switchFont = nullptr;

// The touch type scale: Title ~22 dp, Row 18 dp, Small 14 dp. Rasterized on touch only
// (metricScale > 1); null elsewhere, which means the UI font.
enum class TextStyle { Title, Row, Small };
float TextStylePx(TextStyle style, float metricScale = 1.0f);
inline ImFont* g_titleFont = nullptr;
inline ImFont* g_rowFont = nullptr;
inline ImFont* g_smallFont = nullptr;
ImFont* StyleFont(TextStyle style);

// The desktop browser's type scale (unused on touch, where ImGuiLayer leaves it null).
enum class DeskText { Title, Body, Label, Meta, Badge, Count };
float DeskTextPx(DeskText style);
inline ImFont* g_deskFonts[(int)DeskText::Count] = {};
inline ImFont* DeskFont(DeskText style) { return g_deskFonts[(int)style]; }

}  // namespace mp::ui
