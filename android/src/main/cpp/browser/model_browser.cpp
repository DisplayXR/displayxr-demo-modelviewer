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

struct FontScope {
	explicit FontScope(TextStyle style) { ImGui::PushFont(mp::ui::StyleFont(style)); }
	~FontScope() { ImGui::PopFont(); }
	FontScope(const FontScope &) = delete;
	FontScope &operator=(const FontScope &) = delete;
};

bool Inside(float x, float y, ImVec2 a, ImVec2 b) { return x >= a.x && y >= a.y && x < b.x && y < b.y; }

// The tile's caption: the model's title, without the file extension.
std::string TitleOf(const SampleProvider *provider, const mp::browser::MediaItem &item)
{
	const SampleModel *m = provider ? provider->Model(item.id) : nullptr;
	return m ? m->title : item.name;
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
	cache_.Reset(kSlots);
	mp::browser::Source samples;
	samples.kind = mp::browser::SourceKind::All;
	samples.name = "Samples";
	samples.bit = 0;
	samples.mode = mp::browser::SourceMode::Flat;
	samples.byOrder = true;
	library_.SetSources({samples});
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
	scroller_.SetOffset(0.0f);
	pressed_ = Target::None;
	wasDown_ = false;
	if (provider_ == nullptr) return;
	provider_->Refresh();
	std::vector<mp::browser::MediaItem> items;
	if (provider_->TakeItems(items)) {
		library_.SetItems(std::move(items));
		shown_ = library_.Sources().empty()
		             ? std::vector<size_t>()
		             : library_.Query(library_.Sources()[0], mp::browser::ViewOptions());
	}
}

void
ModelBrowser::PumpThumbnails(size_t first, size_t end)
{
	std::vector<mp::browser::ThumbnailRequest> wanted;
	for (size_t p = first; p < end && p < shown_.size(); ++p) {
		const int64_t id = library_.Items()[shown_[p]].id;
		if (cache_.Contains(id) || std::find(asked_.begin(), asked_.end(), id) != asked_.end()) continue;
		mp::browser::ThumbnailRequest r;
		r.id = id;
		r.maxEdge = kTile;
		wanted.push_back(r);
	}
	if (wanted.empty()) return;
	provider_->WantThumbnails(wanted);
	mp::browser::Thumbnail t;
	for (size_t n = 0; n < kUploadsPerFrame && provider_->TakeThumbnail(t); ++n) {
		if (t.width == 0 || t.height == 0) {
			asked_.push_back(t.id);  // none to be had: the tile keeps its placeholder
			continue;
		}
		int slot = -1;
		if (!cache_.Assign(t.id, slot)) break;
		if (!atlas_.Upload(slot, t.rgba.data(), t.width, t.height)) {
			cache_.Remove(t.id);
			break;
		}
	}
}

ModelBrowser::Action
ModelBrowser::Build(float hudW, float hudH, double now)
{
	if (!ready_) return Action::None;
	cache_.NextFrame();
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
	int columns = mp::browser::GridColumns(widthDp);
	float tile = std::floor((hudW - 2.0f * margin - gutter * (float)(columns - 1)) / (float)columns);
	const float maxTile = std::round(Dp(kMaxTileDp));
	if (tile > maxTile) tile = maxTile;
	float captionH = 0.0f;
	{
		FontScope f(TextStyle::Row);
		captionH = std::round(ImGui::GetFontSize() + Dp(16.0f));
	}
	grid_.Build({shown_.size()}, false, columns, tile, gutter, 0.0f, tile + captionH);
	const float rowW = std::min((float)columns, (float)std::max<size_t>(1, shown_.size())) * (tile + gutter) - gutter;
	const float gridX = std::round((hudW - rowW) * 0.5f);
	const float gridY = gridTop + std::round(Dp(8.0f));
	scroller_.SetSlop(Dp(8.0f));
	scroller_.SetLimit(std::max(0.0f, grid_.Height() + Dp(8.0f) - viewH));

	// ── Pointer (ImGuiLayer::PushPointer feeds io; one finger) ──
	Action action = Action::None;
	const bool down = io.MouseDown[0];
	const bool valid = ImGui::IsMousePosValid(&io.MousePos);
	const float mx = io.MousePos.x, my = io.MousePos.y;
	if (down && !wasDown_ && valid) {
		pressX_ = mx;
		pressY_ = my;
		if (Inside(mx, my, backA, backB)) {
			pressed_ = Target::Back;
		} else if (Inside(mx, my, otherA, otherB)) {
			pressed_ = Target::OtherFiles;
		} else if (my >= gridTop && my < gridBottom) {
			pressed_ = Target::Grid;
			scroller_.Press(mx, my, now);
			size_t p = 0;
			pressedTile_ = grid_.TileAt(mx - gridX, my - gridY + scroller_.Offset(), p) && p < shown_.size()
			                   ? (long)p
			                   : -1;
		} else {
			pressed_ = Target::None;
		}
	} else if (down && valid && pressed_ == Target::Grid) {
		scroller_.Move(mx, my, now);
	} else if (!down && wasDown_) {
		if (pressed_ == Target::Grid) {
			if (scroller_.Release(now) && pressedTile_ >= 0 && (size_t)pressedTile_ < shown_.size()) {
				provider_->Open(library_.Items()[shown_[(size_t)pressedTile_]].id);
				action = Action::Picked;
			}
			pressedTile_ = -1;
		} else if (pressed_ == Target::Back && (!valid || Inside(mx, my, backA, backB))) {
			action = Action::Close;
		} else if (pressed_ == Target::OtherFiles && (!valid || Inside(mx, my, otherA, otherB))) {
			action = Action::OtherFiles;
		}
		pressed_ = Target::None;
	}
	wasDown_ = down;
	scroller_.Update(now);
	(void)scroller_.TakeLongPress(now);  // no long-press menu here: a held tile is just a tap

	// ── Draw ──
	dl->AddRectFilled(ImVec2(0, 0), ImVec2(hudW, hudH), kPage);

	// Grid first, clipped to its band, so it scrolls under the bars.
	dl->PushClipRect(ImVec2(0.0f, gridTop), ImVec2(hudW, gridBottom), true);
	size_t first = 0, end = 0;
	grid_.Range(scroller_.Offset(), scroller_.Offset() + viewH, first, end);
	PumpThumbnails(first, end);
	const float rounding = std::round(Dp(12.0f));
	for (size_t p = first; p < end && p < shown_.size(); ++p) {
		float tx = 0.0f, ty = 0.0f;
		if (!grid_.TilePos(p, tx, ty)) continue;
		const ImVec2 a(gridX + tx, gridY + ty - scroller_.Offset());
		const ImVec2 b(a.x + tile, a.y + tile);
		const mp::browser::MediaItem &item = library_.Items()[shown_[p]];
		dl->AddRectFilled(a, b, kTileBg, rounding);
		int slot = -1;
		mp::browser::ThumbnailAtlas::Thumb thumb;
		if (cache_.Use(item.id, slot) && atlas_.Get(slot, thumb)) {
			dl->AddImageRounded(thumb.texture, a, b, thumb.uv0, thumb.uv1, IM_COL32_WHITE, rounding);
		} else {
			mp::ui::DrawGlyph(dl, Glyph::Files, ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f), tile * 0.4f, kDim);
		}
		if (pressed_ == Target::Grid && scroller_.Pressed() && !scroller_.Dragging() && pressedTile_ == (long)p) {
			dl->AddRectFilled(a, b, kPressed, rounding);
		}
		FontScope f(TextStyle::Row);
		const std::string caption = mp::ui::FitText(TitleOf(provider_, item), tile);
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
