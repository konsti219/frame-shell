/*
 * WiVRn VR streaming
 * Copyright (C) 2024  Guillaume Meunier <guillaume.meunier@centraliens.net>
 * Copyright (C) 2024  Patrick Nicolas <patricknicolas@laposte.net>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#pragma once

#include "wivrn_discover.h"
#include "wivrn_packets.h"

#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <simdjson.h>
#include <string>
#include <type_traits>
#include <vector>
#include <openxr/openxr.h>

namespace xr
{
class session;
class system;
} // namespace xr

// key <-> member serialization descriptor, defined in configuration.cpp
template <typename>
struct config_field;

enum class feature
{
	microphone,
	hand_tracking,
	eye_gaze,
	face_tracking,
	body_tracking,
};

enum class posture
{
	standing,
	seated,
};

class configuration
{
public:
	// How a PC streams to the headset; each PC has its own
	struct stream_config
	{
		float resolution_scale = 1.2;
		std::optional<wivrn::video_codec> codec;
		uint32_t bitrate_bps = 50'000'000;
		// Frame shell PC desktop streams: kbit/s per 1920×1080 of pixels (scaled per monitor), H.264 or HEVC
		uint32_t desktop_bitrate_kbps = 16'000;
		wivrn::video_codec desktop_codec = wivrn::video_codec::h264;
		// Parity the PC adds to each video frame, in percent of its shards (from_headset::link_settings)
		uint32_t fec_percent = 10;
		// How much earlier than the slowest 0.5% of frames need the PC aims to have frames decoded (from_headset::link_settings)
		uint32_t frame_margin_ms = 1;
		// Streamed size as a fraction of the render size; unset: the default for the headset's features
		std::optional<float> stream_scale;
	};

	struct server_data
	{
		bool autoconnect;
		bool manual;
		bool visible;
		bool compatible;

		wivrn_discover::service service;
		bool remembered = false;
		stream_config stream;
	};

	std::map<std::string, server_data> servers;
	float preferred_refresh_rate = 0;
	std::optional<float> minimum_refresh_rate;
	// Steam Frame lids and pupils from Babble's eye model plus per-eye gaze, sent for VRChat's native eye and face tracking on the PC
	bool eye_expressions = true;
	// One eye model update per this many camera frames
	uint32_t eye_expressions_divisor = 1;
	// Let the runtime expand the foveated stream (XR_FRAME_foveated_projection) instead of a full-size pass here
	bool runtime_defoveation = true;
	uint8_t bit_depth = 10;
	bool multilink_enabled = true;
	// Which links the stream uses: "preferred" (the preferred link while it works, else all links), "all" or "fastest"
	std::string link_mode = "preferred";
	// Interface name of the preferred link; empty means none
	std::string preferred_interface;

	bool passthrough_enabled = false;
	// XR_META_boundary_visibility, the boundary is always shown outside passthrough
	bool passthrough_boundary_enabled = false;
	bool mic_unprocessed_audio = false;

	// Input forwarding, per device. Off by default; only effective if the server permits it.
	bool forward_keyboard = false;
	bool forward_mouse = false;
	bool forward_gamepad = false;
	bool emulated_gamepad = false;

	std::underlying_type_t<wivrn::from_headset::body_part_mask> body_part_mask = ~0;

	bool enable_stream_gui = true;

	// application launcher: list vs grid, and grid icon size, 0 small 1 medium 2 large
	bool app_list_view = false;
	uint32_t app_icon_size = 0;

	// interface theme, defaults match the built-in "Dark" preset and "Blue" accent
	std::string theme_preset = "Dark";
	std::string theme_accent = "Blue";
	float theme_rounding = 8;
	float theme_card_rounding = 14;
	float theme_font_scale = 1.0;
	float theme_background_alpha = 0.75;

	// XR_FB_composition_layer_settings extension flags
	struct openxr_post_processing_settings
	{
		XrCompositionLayerSettingsFlagsFB super_sampling = 0;
		XrCompositionLayerSettingsFlagsFB sharpening = 0;
	};
	openxr_post_processing_settings openxr_post_processing{};

	std::string virtual_keyboard_layout = "QWERTY";

	std::string environment_model = "assets://ground.glb";

	bool override_foveation_enable = false;
	float override_foveation_pitch = -10 * M_PI / 180;
	float override_foveation_distance = 3;

	bool high_power_mode = true;
	uint32_t fps_divider = 1;

	bool usb_network = false;

	// Allow unsafe config values
	bool extended_config = false;

	bool first_run = true;

	std::string locale;

	bool check_feature(feature f) const;
	void set_feature(feature f, bool state);

	static constexpr float default_height_offset_standing = 0;
	static constexpr float default_height_offset_seated = 0.45;

private:
	mutable std::mutex mutex;
	std::map<feature, bool> features;
	float height_offset_standing = default_height_offset_standing;
	float height_offset_seated = default_height_offset_seated;
	posture default_posture = posture::standing;

	// table of scalar settings shared by save()/load(); non-scalar settings are explicit
	static const std::vector<config_field<configuration>> & config_fields();
	static const std::vector<config_field<stream_config>> & stream_fields();

public:
	configuration(xr::system &, xr::session &);
	configuration(xr::system &, xr::session &, const std::filesystem::path &);

	void save();

	// A PC's stream settings, by its key in servers
	stream_config & stream(const std::string & cookie)
	{
		return servers[cookie].stream;
	}

	static void set_stream_scale(stream_config &, float);
	float get_stream_scale(const stream_config &) const;
	float chosen_stream_scale(const stream_config & stream) const
	{
		return stream.stream_scale.value_or(get_default_stream_scale());
	}
	float max_stream_scale(const stream_config &) const;
	float get_default_stream_scale() const;

	float get_height_offset() const;
	void set_height_offset(float);

	posture get_posture() const;
	void set_posture(posture);

	uint32_t max_bitrate(bool extended) const
	{
		return extended ? 800'000'000u : 400'000'000u;
	}

	uint32_t max_bitrate() const
	{
		return max_bitrate(extended_config);
	}
};
