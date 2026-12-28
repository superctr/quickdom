// Copyright 2026 Ian Karlsson
//! \file
//! Pictures of pixels made smaller with a Lanczos filter (three lobes, widened by the ratio), each axis apart, in
//! premultiplied alpha: a still picture's smaller sizes for the GPU's sampling between them, and its copy at the size
//! it is drawn.
#pragma once

#include <cstdint>
#include <vector>

namespace qdom
{

//! RGBA pixels (straight alpha, the first row the top) from one size to another; the result width * height * 4
//! bytes. Made larger along an axis, the filter is the plain Lanczos kernel there.
std::vector<uint8_t> resample(const uint8_t *rgba, int width, int height, int to_width, int to_height);

} // namespace qdom
