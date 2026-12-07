// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "gltf_info.h"

#include "json.hpp"  // nlohmann/json, bundled with tinygltf

#include <cstring>
#include <string>

namespace mvbrowser {

namespace {

constexpr uint32_t kGlbMagic = 0x46546C67u;      // "glTF"
constexpr uint32_t kChunkJson = 0x4E4F534Au;     // "JSON"
constexpr uint64_t kMaxJson = 32ull << 20;       // refuse a JSON larger than this

uint32_t U32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

} // namespace

GltfInfo
ReadGltfInfo(const ReadAt &read, uint64_t size)
{
	GltfInfo info;
	uint64_t jsonAt = 0, jsonLen = size;
	uint8_t head[20];
	if (size >= sizeof(head) && read(0, sizeof(head), head) && U32(head) == kGlbMagic) {
		// .glb: magic, version, length, then chunk 0 = { length, type "JSON", data }.
		if (U32(head + 16) != kChunkJson) return info;
		jsonAt = 20;
		jsonLen = U32(head + 12);
		if (jsonAt + jsonLen > size) return info;
	}
	if (jsonLen == 0 || jsonLen > kMaxJson) return info;
	std::string text((size_t)jsonLen, '\0');
	if (!read(jsonAt, (size_t)jsonLen, text.data())) return info;
	const nlohmann::json j = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
	if (j.is_discarded() || !j.is_object()) return info;
	info.ok = true;
	const auto it = j.find("animations");
	if (it != j.end() && it->is_array()) info.animations = (int)it->size();
	return info;
}

} // namespace mvbrowser
