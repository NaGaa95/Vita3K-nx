// Copyright (c) 2012- PPSSPP Project.
// Adapted from Cemu-NX's native LSFG shader preparation (GPL-2.0-or-later).
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License, version 2 or later.

#include "LSFGShaders.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <thread>
#include <vector>

#include <lsfg/common/cache_format.hpp>
#include <lsfg/common/cache_store.hpp>
#include <lsfg/common/prepare.hpp>
#include <lsfg/common/version.hpp>

namespace Deko3DLSFG {

PreparedShaders PrepareShaders(bool performance, bool requestFp16, bool requestLsfg4, const std::atomic<bool> &cancel,
							   const std::string &dll, const std::string &cacheRoot) {
	PreparedShaders result;
	try {
		if (cancel) {
			result.cancelled = true;
			return result;
		}
		const auto t0 = std::chrono::steady_clock::now();
		std::ifstream file(dll, std::ios::binary | std::ios::ate);
		const auto size = file ? file.tellg() : std::streampos(-1);
		if (size <= 0 || size > 512 * 1024 * 1024) {
			result.error = "Lossless.dll could not be read";
			return result;
		}
		std::vector<uint8_t> image((size_t)size);
		file.seekg(0);
		if (!file.read((char *)image.data(), image.size())) {
			result.error = "Lossless.dll could not be read";
			return result;
		}
		result.usedLsfg4 = requestLsfg4 && lsfg::shaders::has_lsfg4(image);
		const auto digest = lsfg::sha256(image);
		const auto t1 = std::chrono::steady_clock::now();
		result.readHashMs = static_cast<uint32_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count());

		auto tryPrecision = [&](lsfg::shaders::Precision shaderPrecision, lsfg::cache::Precision cachePrecision,
								std::string &outDir, std::string &outErr, bool &outCacheHit) -> bool {
			outCacheHit = false;
			lsfg::prepare::Options options;
			options.precision = shaderPrecision;
			options.graph.performance = performance;
			options.graph.lsfg4 = result.usedLsfg4;
			const auto key = lsfg::cache::cache_key({image, lsfg::cache::extractor_version, lsfg::version::spirv_cross_revision,
													 lsfg::version::uam_revision, options.translation.glsl_version,
													 lsfg::cache::pack_options(cachePrecision, options.graph),
													 lsfg::cache::backend_abi_version});
			outDir = lsfg::cache::directory_for(cacheRoot, key);
			lsfg::cache::Loaded cached;
			if (lsfg::succeeded(lsfg::cache::read(outDir, cached)) && cached.header.dll_hash == digest &&
				cached.header.dll_size == image.size() && cached.header.shader_precision == (uint32_t)cachePrecision &&
				lsfg::cache::pack_options(cachePrecision, lsfg::cache::configuration(cached.header)) ==
					lsfg::cache::pack_options(cachePrecision, options.graph)) {
				outCacheHit = true;
				return true;
			}
			lsfg::prepare::Result prepared;
			const auto status = lsfg::prepare::run(image, options, prepared, [&](const auto &) {
				if (cancel) {
					throw std::runtime_error("Native LSFG preparation cancelled");
				}
				// Let the emulator's own shader compiles take UAM between modules.
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			});
			if (cancel) {
				return false;
			}
			if (!lsfg::succeeded(status)) {
				outErr = "Native LSFG shader preparation failed: " + std::string(lsfg::error_name(status));
				return false;
			}
			std::error_code filesystemError;
			std::filesystem::create_directories(outDir, filesystemError);
			if (filesystemError || !lsfg::succeeded(lsfg::cache::write(outDir, prepared.contents)) ||
				!lsfg::succeeded(lsfg::cache::read(outDir, cached)) || !lsfg::cache::same_modules(cached, prepared.contents)) {
				outErr = "Native LSFG shader cache could not be saved and verified";
				return false;
			}
			return true;
		};

		// On Switch 2 (uam2rt), attempt FP16 if requested and fall back cleanly to FP32 if the
		// compiler rejects half-float GLSL emitted by SPIRV-Cross. Switch 1 (uam) stays FP32.
#ifdef __SWITCH2__
		if (requestFp16) {
			std::string fp16Dir, fp16Err;
			bool hit = false;
			if (tryPrecision(lsfg::shaders::Precision::low, lsfg::cache::Precision::low, fp16Dir, fp16Err, hit)) {
				result.directory = std::move(fp16Dir);
				result.usedFp16 = true;
				result.cacheHit = hit;
				result.prepareMs = static_cast<uint32_t>(
					std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t1).count());
				result.cancelled = cancel;
				return result;
			}
			if (cancel) {
				result.cancelled = true;
				return result;
			}
		}
#else
		(void)requestFp16;
#endif

		std::string fp32Dir, fp32Err;
		bool hit = false;
		if (tryPrecision(lsfg::shaders::Precision::high, lsfg::cache::Precision::high, fp32Dir, fp32Err, hit)) {
			result.directory = std::move(fp32Dir);
			result.usedFp16 = false;
			result.cacheHit = hit;
			result.prepareMs = static_cast<uint32_t>(
				std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t1).count());
			result.cancelled = cancel;
			return result;
		}
		result.cancelled = cancel;
		if (!result.cancelled) {
			result.error = std::move(fp32Err);
		}
	} catch (const std::exception &error) {
		result.cancelled = cancel;
		if (!result.cancelled) {
			result.error = error.what();
		}
	}
	return result;
}

} // namespace Deko3DLSFG
