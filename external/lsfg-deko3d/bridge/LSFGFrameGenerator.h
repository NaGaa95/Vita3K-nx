// Copyright (c) 2012- PPSSPP Project.
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License, version 2 or later.

#pragma once

#if defined(__SWITCH2__)
#include <drako3d.hpp>
#else
#include <deko3d.hpp>
#endif
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace Deko3DLSFG {

struct Config {
	bool performance = true;
	unsigned flowDenominator = 4;
	uint32_t generatedFrames = 1; // 1..3 (2x..4x)
	bool useFp16 = false;
	bool lsfg4 = false; // as the shaders were prepared
};

struct Services {
	DkDevice device = nullptr;
	uint32_t scratchPerWarp = 0;
	std::function<dk::UniqueMemBlock(uint32_t, uint32_t, const char *)> allocate;
	std::function<void(dk::UniqueMemBlock)> retire;
	std::function<void(const std::string &)> log;
};

class FrameGenerator {
public:
	virtual ~FrameGenerator() = default;
	// Generates up to `count` intermediate frames at the given normalized `timestamps` in (0, 1).
	// Returns the number of generated frames ready for presentation (0 during warmup or when count == 0).
	virtual uint32_t Generate(DkCmdBuf commands, const DkImage &source, uint32_t width, uint32_t height,
							  const float *timestamps, uint32_t count) = 0;
	virtual const DkImage *InputImage() const = 0;
	virtual const DkImage *GeneratedImage(uint32_t index = 0) const = 0;
	virtual uint32_t MaxGeneratedFrames() const = 0;
	virtual bool Failed() const = 0;
	virtual void Reset() = 0;
};

// The owner retires all allocations through its normal GPU fence mechanism.
std::unique_ptr<FrameGenerator> CreateFrameGenerator(Services services, const Config &config, const std::string &directory, uint32_t width,
													 uint32_t height);

} // namespace Deko3DLSFG
