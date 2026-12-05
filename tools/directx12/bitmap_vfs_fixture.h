#pragma once

#include "cfile/cfile.h"
#include "cmdline/cmdline.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>

namespace dx12_fixture {

// Small authored images in an isolated temporary VFS; no retail assets or
// user config. Create files before cfile_init builds the directory index.
class BitmapVfs {
public:
	BitmapVfs() : _previousDirectory(std::filesystem::current_path()), _portable(Cmdline_portable_mode)
	{
		const auto temporary = std::filesystem::temp_directory_path();
		const auto token = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
		std::filesystem::path root;
		for (int attempt = 0; attempt < 8; ++attempt) {
			auto candidate = temporary / ("fso-dx12-vfs-" + token + "-" + std::to_string(attempt));
			if (std::filesystem::create_directory(candidate)) {
				root = std::move(candidate);
				break;
			}
		}
		if (root.empty()) {
			throw std::runtime_error("Could not reserve an isolated DX12 VFS directory");
		}
		_root = std::move(root);
		try {
			const auto hud = _root / "data" / "hud";
			std::filesystem::create_directories(hud);
			write(hud / "dx12_vfs_palette.png", PalettePng);
			write(hud / "dx12_vfs_anim.eff", std::string("$Type: png\n$Frames: 2\n$FPS: 10\n"));
			write(hud / "dx12_vfs_anim_0000.png", makePalettePng(0, 255, 0));
			write(hud / "dx12_vfs_anim_0001.png", makePalettePng(0, 0, 255));
			write(hud / "dx12_vfs_apng.png", AnimatedPng);
			const auto pcx = makePcx();
			write(hud / "dx12_vfs_color.pcx", pcx);
			write(hud / "dx12_vfs_raw.pcx", pcx);
			Cmdline_portable_mode = true;
			const auto executable = (_root / "fake.exe").make_preferred().string();
			if (executable.size() >= CFILE_ROOT_DIRECTORY_LEN || cfile_init(executable.c_str()) != 0) {
				throw std::runtime_error("DX12 fixture could not initialize its VFS");
			}
			_open = true;
		} catch (...) {
			cleanup();
			throw;
		}
	}

	~BitmapVfs() { cleanup(); }
	BitmapVfs(const BitmapVfs&) = delete;
	BitmapVfs& operator=(const BitmapVfs&) = delete;

private:
	void cleanup() noexcept
	{
		if (_open) {
			cfile_close();
		}
		Cmdline_portable_mode = _portable;
		std::error_code ignored;
		std::filesystem::current_path(_previousDirectory, ignored);
		std::filesystem::remove_all(_root, ignored);
	}

	template <typename Bytes>
	static void write(const std::filesystem::path& path, const Bytes& bytes)
	{
		std::ofstream output(path, std::ios::binary);
		output.exceptions(std::ios::failbit | std::ios::badbit);
		output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
		output.close();
	}

	static std::array<std::uint8_t, 128 + 2 + 1 + 768> makePcx()
	{
		std::array<std::uint8_t, 128 + 2 + 1 + 768> bytes{};
		bytes[0] = 10; // manufacturer
		bytes[1] = 5;  // version
		bytes[2] = 1;  // RLE
		bytes[3] = 8;  // bits per plane
		bytes[8] = 1;  // Xmax = 1 -> width 2
		bytes[65] = 1; // one indexed plane
		bytes[66] = 2; // scanline length
		bytes[68] = 1; // palette type
		bytes[128] = bytes[129] = 5; // same non-special gauge index across both pixels
		bytes[130] = 12; // 256-color palette marker
		// Index 5 is magenta in color mode (luminance 170), but index 5
		// means gauge coverage 85. The deliberate difference catches a
		// color-to-luminance approximation or raw (5) normalization.
		bytes[131 + 5 * 3] = bytes[131 + 5 * 3 + 2] = 255;
		return bytes;
	}

	// 1×1 indexed PNG with one opaque (32,96,160) palette entry. The
	// VFS header advertises one byte/pixel, but libpng expands it to BGR24.
	static constexpr std::array<std::uint8_t, 82> PalettePng{{
		0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
		0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
		0x08, 0x03, 0x00, 0x00, 0x00, 0x28, 0xcb, 0x34, 0xbb, 0x00, 0x00, 0x00,
		0x03, 0x50, 0x4c, 0x54, 0x45, 0x20, 0x60, 0xa0, 0x2c, 0x1c, 0xb3, 0x75,
		0x00, 0x00, 0x00, 0x0a, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0x60,
		0x00, 0x00, 0x00, 0x02, 0x00, 0x01, 0x48, 0xaf, 0xa4, 0x71, 0x00, 0x00,
		0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82,
	}};
	static std::array<std::uint8_t, 82> makePalettePng(std::uint8_t red, std::uint8_t green, std::uint8_t blue)
	{
		auto bytes = PalettePng;
		bytes[41] = red;
		bytes[42] = green;
		bytes[43] = blue;
		std::uint32_t crc = 0xffffffff;
		for (std::size_t i = 37; i < 44; ++i) {
			crc ^= bytes[i];
			for (int bit = 0; bit < 8; ++bit) {
				crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
			}
		}
		crc ^= 0xffffffff;
		for (int i = 0; i < 4; ++i) {
			bytes[44 + i] = static_cast<std::uint8_t>(crc >> (24 - 8 * i));
		}
		return bytes;
	}
	// Authored two-frame RGBA APNG, opaque red then opaque blue.
	static constexpr std::array<std::uint8_t, 195> AnimatedPng{{
		0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
		0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
		0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4, 0x89, 0x00, 0x00, 0x00,
		0x08, 0x61, 0x63, 0x54, 0x4c, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
		0x00, 0xf3, 0x8d, 0x93, 0x70, 0x00, 0x00, 0x00, 0x1a, 0x66, 0x63, 0x54,
		0x4c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
		0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00,
		0x0a, 0x00, 0x00, 0x5a, 0x7f, 0x30, 0xd0, 0x00, 0x00, 0x00, 0x0d, 0x49,
		0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0xf8, 0xcf, 0xc0, 0xf0, 0x1f, 0x00,
		0x05, 0x00, 0x01, 0xff, 0x89, 0x99, 0x3d, 0x1d, 0x00, 0x00, 0x00, 0x1a,
		0x66, 0x63, 0x54, 0x4c, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
		0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x01, 0x00, 0x0a, 0x00, 0x00, 0xc1, 0x0c, 0xda, 0x04, 0x00, 0x00,
		0x00, 0x11, 0x66, 0x64, 0x41, 0x54, 0x00, 0x00, 0x00, 0x02, 0x78, 0x9c,
		0x63, 0x60, 0x60, 0xf8, 0xff, 0x1f, 0x00, 0x03, 0x02, 0x01, 0xff, 0xf5,
		0x7b, 0xa5, 0xd7, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae,
		0x42, 0x60, 0x82,
	}};
	std::filesystem::path _previousDirectory, _root;
	bool _portable;
	bool _open = false;
};

} // namespace dx12_fixture
