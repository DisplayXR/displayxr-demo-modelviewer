// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "model_browser.h"

#include "sample_provider.h"

#include "Log.h"
#include "ui/Icons.h"
#include "ui/TransportUI.h"
#include "ui/UiScale.h"
#include "ui/UiText.h"

#include "imgui.h"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace mvbrowser {

namespace {

using mp::ui::Dp;
using mp::ui::Glyph;
using mp::ui::TextStyle;

constexpr int kSlots = 16;           // thumbnails kept in the atlas
constexpr uint32_t kTile = 512;      // the committed thumbnails' edge, px
constexpr size_t kUploadsPerFrame = 4;
constexpr float kMaxTileDp = 280.0f;  // a few big tiles read better than a row of small ones

// The player's browser palette (MediaBrowser.cpp), opaque page.
const ImU32 kPage = IM_COL32(13, 15, 20, 255);
const ImU32 kTileBg = IM_COL32(41, 44, 51, 255);
const ImU32 kPressed = IM_COL32(255, 255, 255, 40);
const ImU32 kText = IM_COL32(235, 240, 247, 255);
const ImU32 kDim = IM_COL32(150, 158, 170, 255);
const ImU32 kPill = IM_COL32(255, 255, 255, 20);
const ImU32 kPillPressed = IM_COL32(51, 166, 255, 90);
const ImU32 kBadge = IM_COL32(0, 0, 0, 150);  // over a thumbnail, so dark and see-through

struct FontScope {
	explicit FontScope(TextStyle style) { ImGui::PushFont(mp::ui::StyleFont(style)); }
	~FontScope() { ImGui::PopFont(); }
	FontScope(const FontScope &) = delete;
	FontScope &operator=(const FontScope &) = delete;
};

bool Inside(float x, float y, ImVec2 a, ImVec2 b) { return x >= a.x && y >= a.y && x < b.x && y < b.y; }

// The formats the Android leg loads: .glb and .gltf, any case (see CMakeLists.txt).
bool Opens(const dxr::browser::Item &item)
{
	const size_t dot = item.name.rfind('.');
	if (dot == std::string::npos) return false;
	std::string ext = item.name.substr(dot + 1);
	for (char &c : ext) c = (char)std::tolower((unsigned char)c);
	return ext == "glb" || ext == "gltf";
}

} // namespace

bool
ModelBrowser::Init(VkPhysicalDevice physicalDevice, VkDevice device, uint32_t framesInFlight,
                   SampleProvider *provider, std::string credits)
{
	provider_ = provider;
	credits_ = std::move(credits);
	if (!atlas_.Initialize(physicalDevice, device, kTile, kSlots, framesInFlight)) {
		LOG_ERROR("browser: thumbnail atlas init failed");
		return false;
	}
	feeder_.Reset(kSlots);
	library_.SetDefaultSource("Samples", true);  // one source, in the provider's order
	library_.SetSupported(Opens);
	grid_.SetCentered(true);  // a short row (five samples, wide tiles) sits centred
	ready_ = true;
	Reset();
	return true;
}

void
ModelBrowser::Shutdown()
{
	if (!ready_) return;
	atlas_.Shutdown();
	ready_ = false;
}

void
ModelBrowser::Reset()
{
	grid_.Reset();
	pressed_ = Target::None;
	wasDown_ = false;
	if (provider_ == nullptr) return;
	provider_->Refresh();
	std::vector<dxr::browser::Item> items;
	if (provider_->TakeItems(items)) {
		library_.SetItems(std::move(items));
		shown_ = library_.Sources().empty()
		             ? std::vector<size_t>()
		             : library_.Query(library_.Sources()[0], dxr::browser::ViewOptions());
	}
}

ModelBrowser::Action
ModelBrowser::Build(float hudW, float hudH, double now)
{
	if (!ready_) return Action::None;
	feeder_.NextFrame();
	ImDrawList *dl = ImGui::GetBackgroundDrawList();
	const ImGuiIO &io = ImGui::GetIO();

	// ── Layout, HUD pixels ──
	const float margin = std::round(Dp(16.0f));
	const float gutter = std::round(Dp(12.0f));
	const float top = mp::ui::g_systemBarTop;
	const float barH = std::round(Dp(64.0f));
	const float button = std::round(Dp(48.0f));
	const ImVec2 backA(margin, top + (barH - button) * 0.5f);
	const ImVec2 backB(backA.x + button, backA.y + button);

	// "Other files..." pill, right-aligned in the top bar.
	const char *kOther = "Other files...";
	float otherTextW = 0.0f;
	{
		FontScope f(TextStyle::Row);
		otherTextW = ImGui::CalcTextSize(kOther).x;
	}
	const float pillH = button;
	const float pillW = std::round(Dp(16.0f) + Dp(24.0f) + Dp(8.0f) + otherTextW + Dp(16.0f));
	const ImVec2 otherA(hudW - margin - pillW, top + (barH - pillH) * 0.5f);
	const ImVec2 otherB(hudW - margin, otherA.y + pillH);

	// The credits footer: the licences the bundled models ask for, always on show.
	std::vector<std::string> creditLines;
	float creditLineH = 0.0f;
	{
		FontScope f(TextStyle::Small);
		creditLines = mp::ui::WrapText(credits_, hudW - 2.0f * margin);
		creditLineH = ImGui::GetTextLineHeightWithSpacing();
	}
	const float footerH = std::round((float)creditLines.size() * creditLineH + Dp(16.0f));
	const float gridTop = top + barH;
	const float gridBottom = hudH - mp::ui::g_systemBarBottom - footerH;
	const float viewH = std::max(0.0f, gridBottom - gridTop);

	// The grid: the player's column rule, then capped so five models make big tiles.
	const float dp = Dp(1.0f);
	const float widthDp = (hudW - 2.0f * margin) / dp;
	const int columns = dxr::browser::GridColumns(widthDp);
	const float tile = dxr::browser::GridView::TileWidth(hudW - 2.0f * margin, columns, gutter, std::round(Dp(kMaxTileDp)));
	float captionH = 0.0f;
	{
		FontScope f(TextStyle::Row);
		captionH = std::round(ImGui::GetFontSize() + Dp(16.0f));
	}
	grid_.SetViewport(0.0f, gridTop, hudW, viewH);
	grid_.SetPadding(0.0f, std::round(Dp(8.0f)), 0.0f);  // left: ignored, the grid is centred
	grid_.SetSlop(Dp(8.0f));
	grid_.Build({shown_.size()}, false, columns, tile, gutter, 0.0f, tile + captionH);

	// ── Pointer (ImGuiLayer::PushPointer feeds io; one finger) ──
	Action action = Action::None;
	const bool down = io.MouseDown[0];
	const bool valid = ImGui::IsMousePosValid(&io.MousePos);
	const float mx = io.MousePos.x, my = io.MousePos.y;
	if (down && !wasDown_ && valid) {
		if (Inside(mx, my, backA, backB)) {
			pressed_ = Target::Back;
		} else if (Inside(mx, my, otherA, otherB)) {
			pressed_ = Target::OtherFiles;
		} else if (grid_.Press(mx, my, now)) {
			pressed_ = Target::Grid;
		} else {
			pressed_ = Target::None;
		}
	} else if (down && valid && pressed_ == Target::Grid) {
		grid_.Move(mx, my, now);
	} else if (!down && wasDown_) {
		if (pressed_ == Target::Grid) {
			// No long-press menu here: a held tile is just a tap (TakeLongPress is never called).
			size_t p = 0;
			if (grid_.Release(now, p) && p < shown_.size()) {
				provider_->Open(library_.Items()[shown_[p]].id);
				action = Action::Picked;
			}
		} else if (pressed_ == Target::Back && (!valid || Inside(mx, my, backA, backB))) {
			action = Action::Close;
		} else if (pressed_ == Target::OtherFiles && (!valid || Inside(mx, my, otherA, otherB))) {
			action = Action::OtherFiles;
		}
		pressed_ = Target::None;
	}
	wasDown_ = down;
	grid_.Update(now);

	// ── Draw ──
	dl->AddRectFilled(ImVec2(0, 0), ImVec2(hudW, hudH), kPage);

	// Grid first, clipped to its band, so it scrolls under the bars.
	dl->PushClipRect(ImVec2(0.0f, gridTop), ImVec2(hudW, gridBottom), true);
	grid_.Visible(tiles_);
	feeder_.Pump(
	    *provider_, tiles_,
	    [this](size_t position, int64_t &id) {
		    if (position >= shown_.size()) return false;
		    id = library_.Items()[shown_[position]].id;
		    return true;
	    },
	    kTile, kUploadsPerFrame,
	    [this](int slot, const dxr::browser::Thumbnail &t) {
		    return atlas_.Upload(slot, t.rgba.data(), t.width, t.height);  // false: next frame
	    });
	const float rounding = std::round(Dp(12.0f));
	for (const dxr::browser::VisibleTile &t : tiles_) {
		if (t.position >= shown_.size()) continue;
		const ImVec2 a(t.x, t.y);
		const ImVec2 b(a.x + tile, a.y + tile);
		const dxr::browser::Item &item = library_.Items()[shown_[t.position]];
		dl->AddRectFilled(a, b, kTileBg, rounding);
		int slot = -1;
		mp::browser::ThumbnailAtlas::Thumb thumb;
		if (feeder_.Use(item.id, slot) && atlas_.Get(slot, thumb)) {
			dl->AddImageRounded(thumb.texture, a, b, thumb.uv0, thumb.uv1, IM_COL32_WHITE, rounding);
		} else {
			mp::ui::DrawGlyph(dl, Glyph::Files, ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f), tile * 0.4f, kDim);
		}
		if ((item.tags & kTagAnimated) != 0) {
			// "Animated" pill in the tile's top-left corner: a play mark and the word.
			FontScope fs(TextStyle::Small);
			const char *kAnimated = "Animated";
			const ImVec2 textSize = ImGui::CalcTextSize(kAnimated);
			const float inset = std::round(Dp(8.0f));
			const float pad = std::round(Dp(8.0f));
			const float glyph = std::round(Dp(18.0f));
			const float h = std::round(std::max(glyph, textSize.y) + Dp(8.0f));
			const ImVec2 pa(a.x + inset, a.y + inset);
			const ImVec2 pb(pa.x + pad + glyph + Dp(4.0f) + textSize.x + pad, pa.y + h);
			dl->AddRectFilled(pa, pb, kBadge, h * 0.5f);
			mp::ui::DrawGlyph(dl, Glyph::Play, ImVec2(pa.x + pad + glyph * 0.5f, (pa.y + pb.y) * 0.5f), glyph, kText);
			dl->AddText(ImVec2(std::round(pa.x + pad + glyph + Dp(4.0f)), std::round(pa.y + (h - textSize.y) * 0.5f)),
			            kText, kAnimated);
		}
		if (t.pressed) dl->AddRectFilled(a, b, kPressed, rounding);
		FontScope f(TextStyle::Row);
		const std::string caption = mp::ui::FitText(item.Caption(), tile);
		const ImVec2 size = ImGui::CalcTextSize(caption.c_str());
		dl->AddText(ImVec2(std::round(a.x + (tile - size.x) * 0.5f), std::round(b.y + (captionH - size.y) * 0.5f)),
		            kText, caption.c_str());
	}
	dl->PopClipRect();

	// Top bar: Back, the source's name, Other files...
	dl->AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(hudW, gridTop), kPage);
	if (pressed_ == Target::Back) dl->AddRectFilled(backA, backB, kPillPressed, button * 0.5f);
	mp::ui::DrawGlyph(dl, Glyph::Back, ImVec2((backA.x + backB.x) * 0.5f, (backA.y + backB.y) * 0.5f), button, kText);
	{
		FontScope f(TextStyle::Title);
		const char *title = library_.Sources().empty() ? "Samples" : library_.Sources()[0].name.c_str();
		const float h = ImGui::GetFontSize();
		dl->AddText(ImVec2(backB.x + std::round(Dp(12.0f)), std::round(top + (barH - h) * 0.5f)), kText, title);
	}
	dl->AddRectFilled(otherA, otherB, pressed_ == Target::OtherFiles ? kPillPressed : kPill, pillH * 0.5f);
	mp::ui::DrawGlyph(dl, Glyph::Files, ImVec2(otherA.x + Dp(16.0f) + Dp(12.0f), (otherA.y + otherB.y) * 0.5f),
	                  Dp(32.0f), kText);
	{
		FontScope f(TextStyle::Row);
		const float h = ImGui::GetFontSize();
		dl->AddText(ImVec2(std::round(otherA.x + Dp(16.0f) + Dp(24.0f) + Dp(8.0f)), std::round(otherA.y + (pillH - h) * 0.5f)),
		            kText, kOther);
	}

	// Footer: the credits.
	dl->AddRectFilled(ImVec2(0.0f, gridBottom), ImVec2(hudW, hudH), kPage);
	{
		FontScope f(TextStyle::Small);
		float y = gridBottom + std::round(Dp(8.0f));
		for (const std::string &line : creditLines) {
			dl->AddText(ImVec2(margin, std::round(y)), kDim, line.c_str());
			y += creditLineH;
		}
	}
	return action;
}

} // namespace mvbrowser
