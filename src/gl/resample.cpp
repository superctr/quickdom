// Copyright 2026 Ian Karlsson
#include "gl/resample.h"

#include <algorithm>
#include <cmath>

namespace qdom
{

namespace
{

constexpr int LOBES = 3;
constexpr double PI = 3.14159265358979323846;

double lanczos(double x)
{
	x = std::fabs(x);
	if (x < 1e-9)
		return 1;
	if (x >= LOBES)
		return 0;
	const double p = PI * x;
	return LOBES * std::sin(p) * std::sin(p / LOBES) / (p * p);
}

//! Each output pixel's run of input pixels along an axis and their weights, summing to one; the edge pixel stands for
//! those beyond it.
struct Taps
{
	std::vector<int> first, count, at;
	std::vector<float> weights;

	Taps(int from, int to)
	{
		const double ratio = double(from) / double(to), widen = std::max(1.0, ratio), reach = LOBES * widen;
		first.resize(size_t(to));
		count.resize(size_t(to));
		at.resize(size_t(to));
		std::vector<double> w;
		for (int i = 0; i < to; i++)
		{
			const double centre = (i + 0.5) * ratio - 0.5;
			const int j0 = int(std::ceil(centre - reach)), j1 = int(std::floor(centre + reach));
			const int lo = std::clamp(j0, 0, from - 1), hi = std::clamp(j1, 0, from - 1);
			w.assign(size_t(hi - lo + 1), 0.0);
			double sum = 0;
			for (int j = j0; j <= j1; j++)
			{
				const double v = lanczos((j - centre) / widen);
				w[size_t(std::clamp(j, 0, from - 1) - lo)] += v;
				sum += v;
			}
			first[size_t(i)] = lo;
			count[size_t(i)] = hi - lo + 1;
			at[size_t(i)] = int(weights.size());
			for (double v : w)
				weights.push_back(float(sum != 0 ? v / sum : 0));
		}
	}
};

} // namespace

std::vector<uint8_t> resample(const uint8_t *rgba, int width, int height, int to_width, int to_height)
{
	std::vector<uint8_t> out(size_t(to_width) * size_t(to_height) * 4);
	if (width <= 0 || height <= 0 || to_width <= 0 || to_height <= 0)
		return out;
	const Taps across(width, to_width), down(height, to_height);
	const size_t tw = size_t(to_width);

	// across each row, premultiplied
	std::vector<float> row(size_t(width) * 4), mid(tw * size_t(height) * 4);
	for (int y = 0; y < height; y++)
	{
		const uint8_t *s = rgba + size_t(y) * size_t(width) * 4;
		for (size_t x = 0; x < size_t(width); x++)
		{
			const float a = float(s[x * 4 + 3]) * (1.0f / 255.0f);
			row[x * 4 + 0] = float(s[x * 4 + 0]) * a;
			row[x * 4 + 1] = float(s[x * 4 + 1]) * a;
			row[x * 4 + 2] = float(s[x * 4 + 2]) * a;
			row[x * 4 + 3] = float(s[x * 4 + 3]);
		}
		float *d = mid.data() + size_t(y) * tw * 4;
		for (size_t i = 0; i < tw; i++)
		{
			const float *w = across.weights.data() + across.at[i];
			const float *p = row.data() + size_t(across.first[i]) * 4;
			float r = 0, g = 0, b = 0, a = 0;
			for (int k = 0; k < across.count[i]; k++, p += 4)
			{
				r += w[k] * p[0];
				g += w[k] * p[1];
				b += w[k] * p[2];
				a += w[k] * p[3];
			}
			d[i * 4 + 0] = r;
			d[i * 4 + 1] = g;
			d[i * 4 + 2] = b;
			d[i * 4 + 3] = a;
		}
	}

	// down each column, a row of the result at a time, then the alpha taken out again
	std::vector<float> acc(tw * 4);
	for (size_t y = 0; y < size_t(to_height); y++)
	{
		std::fill(acc.begin(), acc.end(), 0.0f);
		const float *w = down.weights.data() + down.at[y];
		for (int k = 0; k < down.count[y]; k++)
		{
			const float *p = mid.data() + size_t(down.first[y] + k) * tw * 4;
			const float wk = w[k];
			for (size_t i = 0; i < tw * 4; i++)
				acc[i] += wk * p[i];
		}
		uint8_t *d = out.data() + y * tw * 4;
		for (size_t i = 0; i < tw; i++)
		{
			const float a = std::clamp(acc[i * 4 + 3], 0.0f, 255.0f);
			const float un = a > 0 ? 255.0f / a : 0.0f;
			for (int c = 0; c < 3; c++)
				d[i * 4 + size_t(c)] = uint8_t(std::lrint(std::clamp(acc[i * 4 + size_t(c)] * un, 0.0f, 255.0f)));
			d[i * 4 + 3] = uint8_t(std::lrint(a));
		}
	}
	return out;
}

} // namespace qdom
