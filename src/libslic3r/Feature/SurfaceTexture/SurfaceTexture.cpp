#include "SurfaceTexture.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <numeric>
#include <unordered_map>

#include <boost/beast/core/detail/base64.hpp>
#include <ankerl/unordered_dense.h>
#include <miniz.h>
#include <tbb/parallel_for.h>

#include "libslic3r/AABBTreeIndirect.hpp"
#include "libslic3r/TriangleMesh.hpp"

namespace Slic3r::SurfaceTexture {

namespace {

constexpr double TwoPi = 2. * 3.14159265358979323846;
// A triangle counts as a wall if it is at least this steep, as the horizontal part of its unit normal.
constexpr double WallThreshold = 0.7;
constexpr int    ProfileBins   = 720;

// ---------------------------------------------------------------------------------------------------------------
// Pattern math. Every pattern is a function of (u, v) in [0, 1) with period 1 in both directions.
// ---------------------------------------------------------------------------------------------------------------

inline double frac(double x) { return x - std::floor(x); }
inline double saturate(double x) { return std::clamp(x, 0., 1.); }
inline double smooth(double a, double b, double x)
{
    const double t = saturate((x - a) / (b - a));
    return t * t * (3. - 2. * t);
}
// 0 at integers, 1 half way.
inline double tri(double x) { return 1. - std::abs(2. * frac(x) - 1.); }
// Signed distance to the nearest integer.
inline double wrap_half(double x) { return x - std::round(x); }

inline uint32_t hash2(int x, int y, uint32_t seed)
{
    uint32_t h = seed * 0x9E3779B1u ^ uint32_t(x) * 0x85EBCA77u ^ uint32_t(y) * 0xC2B2AE3Du;
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    h *= 0x297A2D39u;
    h ^= h >> 15;
    return h;
}
inline double rand01(int x, int y, uint32_t seed) { return double(hash2(x, y, seed)) / 4294967296.; }
inline int    mod(int a, int n) { const int r = a % n; return r < 0 ? r + n : r; }

// Gradient noise on a lattice of nx * ny cells per repeat. About -1 to 1.
double periodic_noise(double u, double v, int nx, int ny, uint32_t seed)
{
    const double x = u * nx, y = v * ny;
    const int    x0 = int(std::floor(x)), y0 = int(std::floor(y));
    const double fx = x - x0, fy = y - y0;
    auto         corner = [&](int dx, int dy) {
        const double a = TwoPi * rand01(mod(x0 + dx, nx), mod(y0 + dy, ny), seed);
        return std::cos(a) * (fx - dx) + std::sin(a) * (fy - dy);
    };
    auto         fade = [](double t) { return t * t * t * (t * (t * 6. - 15.) + 10.); };
    const double sx = fade(fx), sy = fade(fy);
    const double a = corner(0, 0) + sx * (corner(1, 0) - corner(0, 0));
    const double b = corner(0, 1) + sx * (corner(1, 1) - corner(0, 1));
    return 1.5 * (a + sy * (b - a));
}

double periodic_fbm(double u, double v, int nx, int ny, int octaves, uint32_t seed)
{
    double sum = 0., amplitude = 1., total = 0.;
    for (int i = 0; i < octaves; ++i) {
        sum += amplitude * periodic_noise(u, v, nx << i, ny << i, seed + i);
        total += amplitude;
        amplitude *= 0.5;
    }
    return sum / total;
}

// Distances to the nearest and second nearest of n * n jittered points per repeat, in cells.
std::pair<double, double> periodic_voronoi(double u, double v, int n, double jitter, uint32_t seed)
{
    const double x = u * n, y = v * n;
    const int    x0 = int(std::floor(x)), y0 = int(std::floor(y));
    double       f1 = 1e9, f2 = 1e9;
    for (int dy = -2; dy <= 2; ++dy)
        for (int dx = -2; dx <= 2; ++dx) {
            const int    cx = mod(x0 + dx, n), cy = mod(y0 + dy, n);
            const double px = x0 + dx + 0.5 + jitter * (rand01(cx, cy, seed) - 0.5);
            const double py = y0 + dy + 0.5 + jitter * (rand01(cx, cy, seed + 7) - 0.5);
            const double d  = std::hypot(px - x, py - y);
            if (d < f1) {
                f2 = f1;
                f1 = d;
            } else
                f2 = std::min(f2, d);
        }
    return {f1, f2};
}

// Distance from the center of the nearest cell of a hexagonal lattice, measured to its flat sides:
// 0 in the center, 0.5 on the border. Lattice pitch 1, repeat 1 x sqrt(3).
double hex_distance(double u, double v)
{
    const double y  = v * std::sqrt(3.);
    auto         at = [&](double cx, double cy) {
        const double dx = std::abs(wrap_half(u - cx));
        const double dy = std::abs(wrap_half((y - cy) / std::sqrt(3.)) * std::sqrt(3.));
        return std::max(dx, 0.5 * dx + 0.5 * std::sqrt(3.) * dy);
    };
    return std::min(at(0., 0.), at(0.5, 0.5 * std::sqrt(3.)));
}

double hex_round_distance(double u, double v)
{
    const double y  = v * std::sqrt(3.);
    auto         at = [&](double cx, double cy) {
        return std::hypot(wrap_half(u - cx), wrap_half((y - cy) / std::sqrt(3.)) * std::sqrt(3.));
    };
    return std::min(at(0., 0.), at(0.5, 0.5 * std::sqrt(3.)));
}

double pattern_flutes(double u, double) { return 0.5 + 0.5 * std::cos(TwoPi * u); }
double pattern_knurl(double u, double v) { return std::min(tri(u + v), tri(u - v)); }
double pattern_pyramids(double u, double v) { return 1. - 2. * std::max(std::abs(wrap_half(u)), std::abs(wrap_half(v))); }
double pattern_honeycomb(double u, double v) { return 1. - smooth(0.36, 0.44, hex_distance(u, v)); }
double pattern_hex_grid(double u, double v) { return smooth(0.38, 0.45, hex_distance(u, v)); }
double pattern_bubbles(double u, double v)
{
    const double d = hex_round_distance(u, v) / 0.47;
    return d < 1. ? std::sqrt(1. - d * d) : 0.;
}
double pattern_chevron(double u, double v) { return tri(v + 0.5 * tri(u)); }
double pattern_facets(double u, double v)
{
    // Three families of lines at 60 degrees, as folded triangles.
    const double y = v; // the repeat is sqrt(3) high, so the lattice lines are u +- v and 2 v
    return (tri(u + y) + tri(u - y) + tri(2. * y)) / 2.25;
}
double pattern_swell(double u, double v) { return 0.5 + 0.5 * std::cos(TwoPi * (v + 0.16 * std::sin(TwoPi * u))); }
double pattern_gyroid(double u, double v)
{
    const double x = TwoPi * u, y = TwoPi * v, z = 0.25 * TwoPi / 2.;
    const double g = std::sin(x) * std::cos(y) + std::sin(y) * std::cos(z) + std::sin(z) * std::cos(x);
    return 1. - smooth(0.25, 0.75, std::abs(g));
}
double pattern_ogee(double u, double v)
{
    const double g = std::cos(TwoPi * u) + std::cos(TwoPi * v) + 0.35 * std::cos(TwoPi * (u + v)) * std::cos(TwoPi * (u - v));
    return smooth(0.08, 0.5, std::abs(g));
}
double pattern_star(double u, double v)
{
    // Eight pointed star in every square, with the crosses left between them.
    const double x = std::abs(wrap_half(u)), y = std::abs(wrap_half(v));
    const double square  = std::max(x, y);
    const double diamond = (x + y) / std::sqrt(2.);
    const double d       = std::min(square, diamond) - 0.3535;
    return smooth(0.012, 0.05, std::abs(d));
}
double pattern_scales(double u, double v)
{
    // Overlapping round scales. Rows are a quarter of a repeat high and shifted by half a scale.
    const double y = frac(v) * 4.;
    for (int row = 0; row < 3; ++row) {
        const int    base  = int(std::floor(y)) + 2 - row;
        const double dy    = 0.5 * (y - base);
        const double dx    = 2. * wrap_half(u - 0.5 * mod(base, 2));
        const double r     = std::hypot(dx, dy);
        if (dy <= 0. && r <= 1.)
            return saturate(0.25 + 0.75 * r) * (1. - 0.6 * smooth(0.93, 1., r));
    }
    return 0.;
}
double pattern_bricks(double u, double v)
{
    const double y   = frac(v) * 2.;
    const int    row = int(y);
    const double x   = frac(u + 0.5 * row);
    // The repeat is as high as it is wide / 1, so a brick is 1 x 0.5 with equal joints.
    const double dx = std::min(x, 1. - x), dy = 0.5 * std::min(frac(y), 1. - frac(y));
    return smooth(0.02, 0.05, std::min(dx, dy));
}
double pattern_basket(double u, double v)
{
    const double x = frac(u) * 2., y = frac(v) * 2.;
    const bool   over = (int(x) + int(y)) % 2 == 0;
    const double a = frac(x), b = frac(y);
    const double along = over ? a : b, across = over ? b : a;
    const double edge = smooth(0., 0.12, std::min(across, 1. - across));
    return edge * (0.35 + 0.65 * std::sin(0.5 * TwoPi * along));
}
double pattern_knit(double u, double v)
{
    // Columns of V shaped stitches.
    const double x    = frac(u) - 0.5;
    const double side = std::abs(x) * 2.;
    const double t    = frac(v * 1. - 0.45 * side);
    const double yarn = std::sin(0.5 * TwoPi * t);
    const double body = std::sin(0.5 * TwoPi * saturate(0.04 + 0.92 * side));
    return std::pow(saturate(yarn), 0.6) * std::pow(saturate(body), 0.6);
}
double pattern_meander(double u, double v)
{
    static const char *rows[8] = {
        "########",
        "#......#",
        "#.####.#",
        "#.#..#.#",
        "#.#.##.#",
        "#.#....#",
        "#.######",
        "........",
    };
    const int x = std::min(7, int(frac(u) * 8.)), y = std::min(7, int(frac(v) * 8.));
    return rows[7 - y][x] == '#' ? 1. : 0.;
}
double pattern_curls(double u, double v)
{
    // Truchet tiles: quarter circles in a 4 x 4 grid, turned at random.
    const double x = frac(u) * 4., y = frac(v) * 4.;
    const int    cx = int(x), cy = int(y);
    double       a = frac(x), b = frac(y);
    if (rand01(cx, cy, 11) < 0.5)
        a = 1. - a;
    const double d = std::min(std::abs(std::hypot(a, b) - 0.5), std::abs(std::hypot(1. - a, 1. - b) - 0.5));
    return 1. - smooth(0.12, 0.2, d);
}
double pattern_cells(double u, double v)
{
    const auto [f1, f2] = periodic_voronoi(u, v, 4, 0.85, 3);
    return smooth(0.06, 0.2, f2 - f1);
}
double pattern_hammered(double u, double v)
{
    const double d = periodic_voronoi(u, v, 4, 0.8, 21).first;
    return saturate(1.25 * d * d);
}
double pattern_stone(double u, double v) { return 0.5 + 0.75 * periodic_fbm(u, v, 4, 4, 5, 5); }
double pattern_leather(double u, double v)
{
    const double du = 0.02 * periodic_noise(u, v, 6, 6, 31), dv = 0.02 * periodic_noise(u, v, 6, 6, 37);
    const auto [f1, f2] = periodic_voronoi(u + du, v + dv, 8, 0.95, 17);
    return smooth(0.02, 0.35, f2 - f1) * (0.85 + 0.15 * periodic_noise(u, v, 24, 24, 41));
}
double pattern_wood(double u, double v)
{
    const double warp = 0.35 * periodic_fbm(u, v, 3, 1, 3, 51);
    const double ring = tri(5. * u + 2.2 * warp + 0.6 * periodic_noise(u, v, 4, 2, 57));
    return saturate(0.8 * std::pow(ring, 0.7) + 0.25 * periodic_noise(u, v, 48, 4, 61));
}

struct PatternEntry
{
    Pattern pattern;
    double (*fn)(double, double);
};

Params defaults(const char *id, double size, double displacement, double sharpness = 50.)
{
    Params p;
    p.pattern      = id;
    p.size         = size;
    p.displacement = displacement;
    p.sharpness    = sharpness;
    return p;
}

const std::vector<PatternEntry> &entries()
{
    static const double                    s3   = std::sqrt(3.);
    static const std::vector<PatternEntry> list = {
        {{"knurl", "Diamond knurl", "Geometric", 1., defaults("knurl", 6., 0.8)}, pattern_knurl},
        {{"honeycomb", "Honeycomb", "Geometric", s3, defaults("honeycomb", 7., 0.6)}, pattern_honeycomb},
        {{"hexgrid", "Hex grid", "Geometric", s3, defaults("hexgrid", 7., 0.6)}, pattern_hex_grid},
        {{"pyramids", "Pyramids", "Geometric", 1., defaults("pyramids", 6., 0.9)}, pattern_pyramids},
        {{"facets", "Facets", "Geometric", s3, defaults("facets", 10., 0.9)}, pattern_facets},
        {{"chevron", "Chevron", "Geometric", 0.5, defaults("chevron", 10., 0.7)}, pattern_chevron},
        {{"star", "Star lattice", "Geometric", 1., defaults("star", 12., 0.6)}, pattern_star},
        {{"meander", "Greek key", "Geometric", 1., defaults("meander", 10., 0.6)}, pattern_meander},
        {{"flutes", "Flutes", "Flowing", 1., defaults("flutes", 5., 0.9)}, pattern_flutes},
        {{"swell", "Waves", "Flowing", 0.5, defaults("swell", 14., 0.8)}, pattern_swell},
        {{"ogee", "Ogee", "Flowing", 1.4, defaults("ogee", 10., 0.6)}, pattern_ogee},
        {{"gyroid", "Gyroid", "Flowing", 1., defaults("gyroid", 12., 0.7)}, pattern_gyroid},
        {{"curls", "Curls", "Flowing", 1., defaults("curls", 20., 0.6)}, pattern_curls},
        {{"bubbles", "Bubbles", "Flowing", s3, defaults("bubbles", 6., 0.9)}, pattern_bubbles},
        {{"basket", "Basket weave", "Woven", 1., defaults("basket", 9., 0.8)}, pattern_basket},
        {{"knit", "Knit", "Woven", 0.8, defaults("knit", 6., 0.8)}, pattern_knit},
        {{"scales", "Scales", "Woven", 1., defaults("scales", 9., 0.8)}, pattern_scales},
        {{"bricks", "Bricks", "Woven", 1., defaults("bricks", 12., 0.5)}, pattern_bricks},
        {{"cells", "Cells", "Natural", 1., defaults("cells", 24., 0.7)}, pattern_cells},
        {{"hammered", "Hammered", "Natural", 1., defaults("hammered", 24., 0.6)}, pattern_hammered},
        {{"stone", "Stone", "Natural", 1., defaults("stone", 25., 0.8)}, pattern_stone},
        {{"leather", "Leather", "Natural", 1., defaults("leather", 20., 0.4)}, pattern_leather},
        {{"wood", "Wood grain", "Natural", 2., defaults("wood", 20., 0.5)}, pattern_wood},
    };
    return list;
}

// ---------------------------------------------------------------------------------------------------------------
// Raster helpers
// ---------------------------------------------------------------------------------------------------------------

using Raster = std::vector<float>;

// Gaussian blur that wraps around the borders, so a tile stays seamless. Sigmas are in pixels.
Raster periodic_blur(const Raster &in, int w, int h, double sigma_x, double sigma_y)
{
    auto kernel = [](double sigma) {
        const int          r = std::max(1, int(std::ceil(3. * sigma)));
        std::vector<float> k(2 * r + 1);
        float              sum = 0.f;
        for (int i = -r; i <= r; ++i)
            sum += k[i + r] = float(std::exp(-0.5 * i * i / (sigma * sigma)));
        for (float &f : k)
            f /= sum;
        return k;
    };
    Raster tmp = in, out = in;
    if (sigma_x > 0.05) {
        const auto k = kernel(sigma_x);
        const int  r = int(k.size() / 2);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                float s = 0.f;
                for (int i = -r; i <= r; ++i)
                    s += k[i + r] * in[size_t(y) * w + mod(x + i, w)];
                tmp[size_t(y) * w + x] = s;
            }
    }
    out = tmp;
    if (sigma_y > 0.05) {
        const auto k = kernel(sigma_y);
        const int  r = int(k.size() / 2);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                float s = 0.f;
                for (int i = -r; i <= r; ++i)
                    s += k[i + r] * tmp[size_t(mod(y + i, h)) * w + x];
                out[size_t(y) * w + x] = s;
            }
    }
    return out;
}

void normalize(Raster &r)
{
    if (r.empty())
        return;
    const auto [lo, hi] = std::minmax_element(r.begin(), r.end());
    const float a = *lo, range = *hi - *lo;
    for (float &f : r)
        f = range > 1e-6f ? (f - a) / range : 0.f;
}

// Image to a height raster with v pointing up. Makes the borders match unless told to just repeat it.
void image_raster(const Image &image, ImageTiling tiling, Raster &out, int &w, int &h)
{
    const int iw = image.width, ih = image.height;
    auto      px = [&](int x, int y) { return float(image.pixels[size_t(ih - 1 - y) * iw + x]) / 255.f; };
    if (tiling == ImageTiling::Mirror) {
        w = 2 * iw;
        h = 2 * ih;
        out.resize(size_t(w) * h);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                out[size_t(y) * w + x] = px(x < iw ? x : w - 1 - x, y < ih ? y : h - 1 - y);
        return;
    }
    w = iw;
    h = ih;
    out.resize(size_t(w) * h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            out[size_t(y) * w + x] = px(x, y);
    if (tiling == ImageTiling::Blend) {
        // Cross-fade the last part of each axis into what comes before the first, and drop the overlap.
        const int bx = iw / 6, by = ih / 6;
        if (bx < 1 || by < 1)
            return;
        const int nw = iw - bx, nh = ih - by;
        Raster    a(size_t(nw) * ih);
        for (int y = 0; y < ih; ++y)
            for (int x = 0; x < nw; ++x) {
                float f = out[size_t(y) * iw + x];
                if (x < bx) {
                    const float t = float(smooth(0., 1., (x + 0.5) / bx));
                    f = t * f + (1.f - t) * out[size_t(y) * iw + nw + x];
                }
                a[size_t(y) * nw + x] = f;
            }
        Raster b(size_t(nw) * nh);
        for (int y = 0; y < nh; ++y)
            for (int x = 0; x < nw; ++x) {
                float f = a[size_t(y) * nw + x];
                if (y < by) {
                    const float t = float(smooth(0., 1., (y + 0.5) / by));
                    f = t * f + (1.f - t) * a[size_t(nh + y) * nw + x];
                }
                b[size_t(y) * nw + x] = f;
            }
        w   = nw;
        h   = nh;
        out = std::move(b);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Text form of the settings. It uses no character that needs escaping in the config, XML or G-code.
// ---------------------------------------------------------------------------------------------------------------

std::string encode_bytes(const std::vector<uint8_t> &data)
{
    mz_ulong             size = mz_compressBound(mz_ulong(data.size()));
    std::vector<uint8_t> packed(size);
    if (mz_compress2(packed.data(), &size, data.data(), mz_ulong(data.size()), 9) != MZ_OK)
        return {};
    std::string out;
    out.resize(boost::beast::detail::base64::encoded_size(size));
    out.resize(boost::beast::detail::base64::encode(out.data(), packed.data(), size));
    return out;
}

bool decode_bytes(const std::string &text, size_t expected, std::vector<uint8_t> &out)
{
    std::vector<uint8_t> packed(boost::beast::detail::base64::decoded_size(text.size()) + 4);
    const size_t         packed_size = boost::beast::detail::base64::decode(packed.data(), text.data(), text.size()).first;
    out.resize(expected);
    mz_ulong size = mz_ulong(expected);
    return mz_uncompress(out.data(), &size, packed.data(), mz_ulong(packed_size)) == MZ_OK && size == expected;
}

// Locale independent, three decimals, no trailing zeros.
std::string number_to_text(double value)
{
    const long long milli = std::llround(value * 1000.);
    const long long a     = std::abs(milli);
    std::string     out   = (milli < 0 ? "-" : "") + std::to_string(a / 1000);
    if (a % 1000) {
        std::string f = std::to_string(1000 + a % 1000).substr(1);
        while (f.back() == '0')
            f.pop_back();
        out += "." + f;
    }
    return out;
}

bool text_to_number(const std::string &text, double &value)
{
    size_t i        = 0;
    bool   negative = false;
    if (i < text.size() && (text[i] == '-' || text[i] == '+'))
        negative = text[i++] == '-';
    double v = 0., scale = 1.;
    bool   digits = false, point = false;
    for (; i < text.size(); ++i) {
        if (text[i] == '.' && !point)
            point = true;
        else if (text[i] >= '0' && text[i] <= '9') {
            digits = true;
            v      = v * 10. + (text[i] - '0');
            if (point)
                scale *= 10.;
        } else
            return false;
        if (v > 1e15)
            return false;
    }
    if (!digits)
        return false;
    value = (negative ? -v : v) / scale;
    return true;
}

// Names may hold any character, so they are written as hex.
std::string text_to_hex(const std::string &text)
{
    static const char *digits = "0123456789abcdef";
    std::string        out;
    for (unsigned char c : text) {
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}
std::string hex_to_text(const std::string &hex)
{
    auto        value = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : 0; };
    std::string out;
    for (size_t i = 0; i + 1 < hex.size(); i += 2)
        out += char(value(hex[i]) * 16 + value(hex[i + 1]));
    return out;
}

std::vector<std::string> split(const std::string &text, char separator)
{
    std::vector<std::string> out;
    size_t                   begin = 0;
    while (begin <= text.size()) {
        const size_t end = std::min(text.find(separator, begin), text.size());
        if (end > begin)
            out.emplace_back(text.substr(begin, end - begin));
        begin = end + 1;
    }
    return out;
}

// ---------------------------------------------------------------------------------------------------------------
// Geometry helpers
// ---------------------------------------------------------------------------------------------------------------

Vec2d hull_centroid(std::vector<Vec2d> pts)
{
    if (pts.empty())
        return Vec2d::Zero();
    std::sort(pts.begin(), pts.end(), [](const Vec2d &a, const Vec2d &b) { return a.x() < b.x() || (a.x() == b.x() && a.y() < b.y()); });
    auto cross = [](const Vec2d &o, const Vec2d &a, const Vec2d &b) { return (a.x() - o.x()) * (b.y() - o.y()) - (a.y() - o.y()) * (b.x() - o.x()); };
    std::vector<Vec2d> hull(2 * pts.size() + 2);
    size_t             k = 0;
    for (const Vec2d &p : pts) {
        while (k >= 2 && cross(hull[k - 2], hull[k - 1], p) <= 0.)
            --k;
        hull[k++] = p;
    }
    for (size_t i = pts.size() - 1, t = k + 1; i-- > 0;) {
        while (k >= t && cross(hull[k - 2], hull[k - 1], pts[i]) <= 0.)
            --k;
        hull[k++] = pts[i];
    }
    hull.resize(k > 1 ? k - 1 : k);
    double area = 0.;
    Vec2d  c    = Vec2d::Zero();
    for (size_t i = 1; i + 1 < hull.size(); ++i) {
        const double a = cross(hull[0], hull[i], hull[i + 1]);
        area += a;
        c += a * (hull[0] + hull[i] + hull[i + 1]) / 3.;
    }
    if (area > 1e-9)
        return c / area;
    Vec2d mean = Vec2d::Zero();
    for (const Vec2d &p : pts)
        mean += p;
    return mean / double(pts.size());
}

struct UnionFind
{
    std::vector<int> parent;
    explicit UnionFind(size_t n) : parent(n) { std::iota(parent.begin(), parent.end(), 0); }
    int find(int i)
    {
        while (parent[i] != i)
            i = parent[i] = parent[parent[i]];
        return i;
    }
    void join(int a, int b) { parent[find(a)] = find(b); }
};

struct GridKey
{
    int64_t x, y, z;
    bool    operator==(const GridKey &o) const { return x == o.x && y == o.y && z == o.z; }
};
struct GridKeyHash
{
    size_t operator()(const GridKey &k) const { return size_t(k.x * 73856093) ^ size_t(k.y * 19349663) ^ size_t(k.z * 83492791); }
};

// Index of the first vertex at the same place, for each vertex.
std::vector<int> weld(const std::vector<stl_vertex> &vertices)
{
    std::unordered_map<GridKey, int, GridKeyHash> map;
    std::vector<int>                              out(vertices.size());
    for (size_t i = 0; i < vertices.size(); ++i) {
        const auto   &v = vertices[i];
        const GridKey key{std::llround(v.x() * 1000.), std::llround(v.y() * 1000.), std::llround(v.z() * 1000.)};
        out[i] = map.emplace(key, int(i)).first->second;
    }
    return out;
}

} // namespace

// -------------------------------------------------------------------------------------------------------------------

const std::vector<Pattern> &patterns()
{
    static const std::vector<Pattern> list = [] {
        std::vector<Pattern> out;
        for (const PatternEntry &e : entries())
            out.emplace_back(e.pattern);
        return out;
    }();
    return list;
}

const Pattern *find_pattern(const std::string &id)
{
    for (const Pattern &p : patterns())
        if (id == p.id)
            return &p;
    return nullptr;
}

void Params::clamp()
{
    auto limit = [](double &v, double lo, double hi) { v = std::isfinite(v) ? std::clamp(v, lo, hi) : lo; };
    limit(size, 0.5, 500.);
    limit(stretch, 0.1, 10.);
    limit(rotation, -360., 360.);
    limit(displacement, 0., 10.);
    limit(bump, 0., 3.);
    limit(sharpness, 0., 100.);
    limit(shift_x, -1000., 1000.);
    limit(shift_y, -1000., 1000.);
    limit(edge_fade, 0., 50.);
    limit(speed, 0., 2000.);
}

bool Params::operator==(const Params &o) const
{
    return pattern == o.pattern && size == o.size && stretch == o.stretch && rotation == o.rotation && displacement == o.displacement &&
           bump == o.bump && sharpness == o.sharpness && shift_x == o.shift_x && shift_y == o.shift_y && edge_fade == o.edge_fade && speed == o.speed &&
           direction == o.direction && mapping == o.mapping && tiling == o.tiling && invert == o.invert && first_layer == o.first_layer &&
           (image == o.image || (image && o.image && *image == *o.image));
}

std::string serialize(const Slots &slots)
{
    std::string out;
    for (const auto &[slot, p] : slots) {
        if (slot < 1 || slot > MaxSlots)
            continue;
        if (!out.empty())
            out += "|";
        out += "slot=" + std::to_string(slot);
        out += ",pattern=" + p.pattern;
        auto number = [&out](const char *key, double v) { out += std::string(",") + key + "=" + number_to_text(v); };
        number("size", p.size);
        number("stretch", p.stretch);
        number("rotation", p.rotation);
        number("displacement", p.displacement);
        number("bump", p.bump);
        number("sharpness", p.sharpness);
        number("shift_x", p.shift_x);
        number("shift_y", p.shift_y);
        number("edge_fade", p.edge_fade);
        number("speed", p.speed);
        number("direction", int(p.direction));
        number("mapping", int(p.mapping));
        number("tiling", int(p.tiling));
        number("invert", p.invert);
        number("first_layer", p.first_layer);
        if (p.image && p.image->valid()) {
            out += ",image_name=" + text_to_hex(p.image->name);
            number("image_width", p.image->width);
            number("image_height", p.image->height);
            out += ",image_data=" + encode_bytes(p.image->pixels);
        }
    }
    return out;
}

Slots deserialize(const std::string &text)
{
    Slots out;
    for (const std::string &part : split(text, '|')) {
        std::map<std::string, std::string> fields;
        for (const std::string &field : split(part, ',')) {
            const size_t eq = field.find('=');
            if (eq != std::string::npos)
                fields[field.substr(0, eq)] = field.substr(eq + 1);
        }
        auto number = [&fields](const char *key, double fallback) {
            auto   it = fields.find(key);
            double v  = fallback;
            return it != fields.end() && text_to_number(it->second, v) ? v : fallback;
        };
        auto choice = [&number](const char *key, int fallback, int count) {
            const double v = number(key, fallback);
            return v >= 0. && v < count ? int(v) : fallback;
        };
        const int slot = choice("slot", 0, MaxSlots + 1);
        if (slot < 1)
            continue;
        Params p;
        if (auto it = fields.find("pattern"); it != fields.end())
            p.pattern = it->second;
        p.size         = number("size", p.size);
        p.stretch      = number("stretch", p.stretch);
        p.rotation     = number("rotation", p.rotation);
        p.displacement = number("displacement", p.displacement);
        p.bump         = number("bump", p.bump);
        p.sharpness    = number("sharpness", p.sharpness);
        p.shift_x      = number("shift_x", p.shift_x);
        p.shift_y      = number("shift_y", p.shift_y);
        p.edge_fade    = number("edge_fade", p.edge_fade);
        p.speed        = number("speed", p.speed);
        p.direction    = Direction(choice("direction", 0, 3));
        p.mapping      = Mapping(choice("mapping", 0, 3));
        p.tiling       = ImageTiling(choice("tiling", 0, 3));
        p.invert       = number("invert", 0.) > 0.5;
        p.first_layer  = number("first_layer", 0.) > 0.5;
        if (fields.count("image_data")) {
            auto image    = std::make_shared<Image>();
            image->name   = hex_to_text(fields["image_name"]);
            image->width  = choice("image_width", 0, 4 * MaxImageSize + 1);
            image->height = choice("image_height", 0, 4 * MaxImageSize + 1);
            if (image->width > 0 && image->height > 0 &&
                decode_bytes(fields["image_data"], size_t(image->width) * image->height, image->pixels))
                p.image = image;
        }
        if (p.pattern == "image" ? !p.image : find_pattern(p.pattern) == nullptr)
            continue;
        p.clamp();
        out[slot] = std::move(p);
    }
    return out;
}

// -------------------------------------------------------------------------------------------------------------------

Tile::Tile(const Params &params)
{
    Raster raster;
    double aspect = 1.;
    m_width       = params.size;

    if (params.pattern == "image" && params.image && params.image->valid()) {
        image_raster(*params.image, params.tiling, raster, m_cols, m_rows);
        aspect = double(m_rows) / m_cols;
        // A mirrored tile holds the image twice in each direction. The size is that of one image.
        if (params.tiling == ImageTiling::Mirror)
            m_width *= 2.;
    } else {
        const PatternEntry *entry = nullptr;
        for (const PatternEntry &e : entries())
            if (params.pattern == e.pattern.id)
                entry = &e;
        if (entry == nullptr)
            entry = &entries().front();
        aspect = entry->pattern.aspect;
        m_cols = 256;
        m_rows = std::clamp(int(std::lround(256. * aspect)), 64, 512);
        raster.resize(size_t(m_cols) * m_rows);
        for (int y = 0; y < m_rows; ++y)
            for (int x = 0; x < m_cols; ++x)
                raster[size_t(y) * m_cols + x] = float(entry->fn((x + 0.5) / m_cols, (y + 0.5) / m_rows));
    }
    m_height = m_width * aspect * params.stretch;

    normalize(raster);
    if (params.invert)
        for (float &f : raster)
            f = 1.f - f;

    if (params.sharpness < 50.) {
        // Soften. The blur radius is the same in mm along both axes.
        const double t     = (50. - params.sharpness) / 50.;
        const double sigma = 0.09 * t * std::min(m_width, m_height);
        raster             = periodic_blur(raster, m_cols, m_rows, sigma / m_width * m_cols, sigma / m_height * m_rows);
        normalize(raster);
    } else if (params.sharpness > 50.) {
        // Steepen around the middle height until the relief has only two levels.
        const double t    = (params.sharpness - 50.) / 50.;
        const double gain = 1. + 15. * t * t;
        for (float &f : raster)
            f = float(saturate(0.5 + (f - 0.5) * gain));
    }

    m_data.assign(raster.size(), 0.f);
    const double level = params.direction == Direction::Raise ? 0. : params.direction == Direction::Center ? 0.5 : 1.;
    for (size_t i = 0; i < raster.size(); ++i)
        m_data[i] = float(params.displacement * (raster[i] - level));

    if (params.bump > 0.) {
        // Fine detail is what a blur takes away.
        const double sigma  = std::max(0.06 * std::min(m_width, m_height), 0.3);
        const Raster coarse = periodic_blur(raster, m_cols, m_rows, std::min(sigma / m_width, 0.25) * m_cols, std::min(sigma / m_height, 0.25) * m_rows);
        float        peak   = 1e-4f;
        for (size_t i = 0; i < raster.size(); ++i)
            peak = std::max(peak, std::abs(raster[i] - coarse[i]));
        for (size_t i = 0; i < raster.size(); ++i)
            m_data[i] += float(0.5 * params.bump * (raster[i] - coarse[i]) / peak);
    }

    const auto [lo, hi] = std::minmax_element(m_data.begin(), m_data.end());
    m_min = *lo;
    m_max = *hi;
}

double Tile::sample(double u, double v) const
{
    const double x  = frac(u) * m_cols - 0.5, y = frac(v) * m_rows - 0.5;
    const double fx = std::floor(x), fy = std::floor(y);
    const int    x0 = mod(int(fx), m_cols), y0 = mod(int(fy), m_rows);
    const int    x1 = x0 + 1 == m_cols ? 0 : x0 + 1, y1 = y0 + 1 == m_rows ? 0 : y0 + 1;
    const double tx = x - fx, ty = y - fy;
    return (1. - ty) * ((1. - tx) * at(x0, y0) + tx * at(x1, y0)) + ty * ((1. - tx) * at(x0, y1) + tx * at(x1, y1));
}

// -------------------------------------------------------------------------------------------------------------------

// Segments in a grid of cells as large as the distance of interest.
struct Mapper::Border
{
    double                                                     reach;
    std::vector<std::pair<Vec3d, Vec3d>>                       lines;
    std::unordered_map<GridKey, std::vector<int>, GridKeyHash> cells;

    GridKey key(const Vec3d &p) const
    {
        return {int64_t(std::floor(p.x() / reach)), int64_t(std::floor(p.y() / reach)), int64_t(std::floor(p.z() / reach))};
    }
    void add(const Vec3d &a, const Vec3d &b)
    {
        const int id    = int(lines.size());
        const int steps = std::max(1, int(std::ceil((b - a).norm() / (0.5 * reach))));
        lines.emplace_back(a, b);
        for (int i = 0; i <= steps; ++i) {
            std::vector<int> &cell = cells[key(a + (b - a) * (double(i) / steps))];
            if (cell.empty() || cell.back() != id)
                cell.emplace_back(id);
        }
    }
    // Exact below reach, otherwise reach.
    double distance(const Vec3d &p) const
    {
        double        best = reach * reach;
        const GridKey c    = key(p);
        for (int64_t z = c.z - 1; z <= c.z + 1; ++z)
            for (int64_t y = c.y - 1; y <= c.y + 1; ++y)
                for (int64_t x = c.x - 1; x <= c.x + 1; ++x)
                    if (const auto it = cells.find({x, y, z}); it != cells.end())
                        for (int id : it->second) {
                            const Vec3d  d = lines[id].second - lines[id].first, q = p - lines[id].first;
                            const double t = std::clamp(q.dot(d) / std::max(d.squaredNorm(), 1e-12), 0., 1.);
                            best           = std::min(best, (q - t * d).squaredNorm());
                        }
        return std::sqrt(best);
    }
};

Mapper::Mapper(const indexed_triangle_set &facets, const Params &params) : m_params(params), m_tile(params)
{
    const size_t n = facets.indices.size();
    m_triangle_patch.assign(n, -1);
    if (n == 0)
        return;

    // Sort the triangles into walls and tops and join the connected ones into patches.
    std::vector<Vec3d> normals(n);
    std::vector<Kind>  kinds(n, Kind::None);
    std::vector<int>   welded = weld(facets.vertices);
    UnionFind          wall_sets(facets.vertices.size()), top_sets(facets.vertices.size());
    Vec3d              lo = Vec3d::Constant(std::numeric_limits<double>::max()), hi = -lo;
    for (size_t i = 0; i < n; ++i) {
        const auto  &t = facets.indices[i];
        const Vec3d  a = facets.vertices[t[0]].cast<double>(), b = facets.vertices[t[1]].cast<double>(), c = facets.vertices[t[2]].cast<double>();
        for (const Vec3d &p : {a, b, c}) {
            lo = lo.cwiseMin(p);
            hi = hi.cwiseMax(p);
        }
        normals[i]          = 0.5 * (b - a).cross(c - a);
        const double length = normals[i].norm();
        if (length < 1e-12)
            continue;
        if (std::hypot(normals[i].x(), normals[i].y()) >= WallThreshold * length)
            kinds[i] = Kind::Wall;
        else if (normals[i].z() > 0.)
            kinds[i] = Kind::Top;
        else
            continue;
        UnionFind &sets = kinds[i] == Kind::Wall ? wall_sets : top_sets;
        sets.join(welded[t[0]], welded[t[1]]);
        sets.join(welded[t[0]], welded[t[2]]);
    }
    std::map<std::pair<int, int>, int> patch_ids;
    std::vector<std::vector<size_t>>   members;
    for (size_t i = 0; i < n; ++i) {
        if (kinds[i] == Kind::None)
            continue;
        UnionFind &sets = kinds[i] == Kind::Wall ? wall_sets : top_sets;
        const auto key  = std::make_pair(int(kinds[i]), sets.find(welded[facets.indices[i][0]]));
        const auto it   = patch_ids.emplace(key, int(members.size()));
        if (it.second) {
            members.emplace_back();
            m_patches.emplace_back();
            m_patches.back().kind = kinds[i];
        }
        members[it.first->second].emplace_back(i);
        m_triangle_patch[i] = it.first->second;
    }

    const double rotation = params.rotation * TwoPi / 360.;
    const double tw = m_tile.width(), th = m_tile.height();

    for (size_t id = 0; id < m_patches.size(); ++id) {
        Patch &patch   = m_patches[id];
        patch.z0       = lo.z();
        patch.center   = Vec2d(0.5 * (lo.x() + hi.x()), 0.5 * (lo.y() + hi.y()));
        patch.size     = params.size;
        patch.rotation = params.rotation;
        patch.shift    = Vec2d(params.shift_x, params.shift_y);
        double scale = 1., angle = rotation;

        if (patch.kind == Kind::Wall) {
            Vec2d  mean = Vec2d::Zero();
            double area = 0.;
            for (size_t i : members[id]) {
                const Vec2d h(normals[i].x(), normals[i].y());
                mean += h;
                area += normals[i].norm();
            }
            bool wrap = params.mapping == Mapping::Wrap;
            if (params.mapping == Mapping::Auto) {
                // Wrap unless the walls all face about the same way.
                if (mean.norm() < 0.5 * area)
                    wrap = true;
                else {
                    const Vec2d dir  = mean.normalized();
                    double      away = 0.;
                    for (size_t i : members[id]) {
                        const Vec2d h(normals[i].x(), normals[i].y());
                        if (h.dot(dir) < std::cos(15. * TwoPi / 360.) * h.norm())
                            away += normals[i].norm();
                    }
                    wrap = away > 0.02 * area;
                }
            }
            if (!wrap) {
                const Vec2d dir = mean.norm() > 1e-9 ? Vec2d(mean.normalized()) : Vec2d(0., -1.);
                patch.tangent   = Vec2d(-dir.y(), dir.x());
            } else {
                patch.wrap = true;
                std::vector<Vec2d> pts;
                for (size_t i : members[id])
                    for (int k = 0; k < 3; ++k) {
                        const auto &v = facets.vertices[facets.indices[i][k]];
                        pts.emplace_back(v.x(), v.y());
                    }
                patch.center = hull_centroid(std::move(pts));

                // Average radius for each angle, from cross sections at a number of heights.
                std::vector<double> radius(ProfileBins, 0.), weight(ProfileBins, 0.);
                double              zmin = std::numeric_limits<double>::max(), zmax = -zmin, facing = 0.;
                for (size_t i : members[id]) {
                    Vec2d c = Vec2d::Zero();
                    for (int k = 0; k < 3; ++k) {
                        const auto &v = facets.vertices[facets.indices[i][k]];
                        zmin          = std::min(zmin, double(v.z()));
                        zmax          = std::max(zmax, double(v.z()));
                        c += Vec2d(v.x(), v.y()) / 3.;
                    }
                    const Vec2d out = c - patch.center;
                    if (out.norm() > 1e-9)
                        facing += out.normalized().dot(Vec2d(normals[i].x(), normals[i].y()));
                }
                // Inner walls are seen from the other side.
                patch.flip           = facing < 0. ? -1. : 1.;
                constexpr int levels = 25;
                for (size_t i : members[id]) {
                    Vec3d p[3];
                    for (int k = 0; k < 3; ++k)
                        p[k] = facets.vertices[facets.indices[i][k]].cast<double>();
                    for (int level = 0; level < levels; ++level) {
                        const double       z = zmin + (zmax - zmin) * (level + 0.5) / levels;
                        std::vector<Vec2d> cut;
                        for (int k = 0; k < 3; ++k) {
                            const Vec3d &a = p[k], &b = p[(k + 1) % 3];
                            if ((a.z() < z) != (b.z() < z)) {
                                const Vec3d q = a + (b - a) * ((z - a.z()) / (b.z() - a.z()));
                                cut.emplace_back(q.x() - patch.center.x(), q.y() - patch.center.y());
                            }
                        }
                        if (cut.size() != 2)
                            continue;
                        double a0 = std::atan2(cut[0].y(), cut[0].x()) / TwoPi * ProfileBins;
                        double da = wrap_half(std::atan2(cut[1].y(), cut[1].x()) / TwoPi - a0 / ProfileBins) * ProfileBins;
                        if (da < 0.) {
                            std::swap(cut[0], cut[1]);
                            a0 += da;
                            da = -da;
                        }
                        const Vec2d d = cut[1] - cut[0];
                        for (int bin = int(std::ceil(a0)); bin <= a0 + da; ++bin) {
                            const double t   = TwoPi * bin / ProfileBins;
                            const Vec2d  ray(std::cos(t), std::sin(t));
                            const double den = ray.x() * d.y() - ray.y() * d.x();
                            if (std::abs(den) < 1e-9)
                                continue;
                            const double r = (cut[0].x() * d.y() - cut[0].y() * d.x()) / den;
                            if (r > 0.) {
                                radius[mod(bin, ProfileBins)] += r;
                                weight[mod(bin, ProfileBins)] += 1.;
                            }
                        }
                    }
                }
                int filled = 0;
                for (int i = 0; i < ProfileBins; ++i)
                    if (weight[i] > 0.) {
                        radius[i] /= weight[i];
                        ++filled;
                    }
                if (filled == 0)
                    std::fill(radius.begin(), radius.end(), 1.);
                else
                    for (int i = 0; i < ProfileBins; ++i)
                        if (weight[i] == 0.) {
                            int before = 1, after = 1;
                            while (weight[mod(i - before, ProfileBins)] == 0.)
                                ++before;
                            while (weight[mod(i + after, ProfileBins)] == 0.)
                                ++after;
                            radius[i] = (radius[mod(i - before, ProfileBins)] * after + radius[mod(i + after, ProfileBins)] * before) / (before + after);
                        }
                patch.arc.assign(ProfileBins + 1, 0.);
                auto point = [&radius](int i) {
                    const double t = TwoPi * i / ProfileBins;
                    return Vec2d(radius[mod(i, ProfileBins)] * std::cos(t), radius[mod(i, ProfileBins)] * std::sin(t));
                };
                for (int i = 0; i < ProfileBins; ++i)
                    patch.arc[i + 1] = patch.arc[i] + (point(i + 1) - point(i)).norm();
                patch.circumference = patch.arc.back();

                if (filled > 0.6 * ProfileBins) {
                    // Going once around must end on the same spot of the pattern. That holds exactly when the way
                    // around is a whole number of repeats along both texture axes. Take the nearest such numbers
                    // and turn and scale the pattern by the small amount this needs.
                    int nu = int(std::lround(patch.circumference * std::cos(angle) / tw));
                    int nv = int(std::lround(-patch.circumference * std::sin(angle) / th));
                    if (nu == 0 && nv == 0) {
                        if (std::abs(std::cos(angle)) * th >= std::abs(std::sin(angle)) * tw)
                            nu = std::cos(angle) < 0. ? -1 : 1;
                        else
                            nv = std::sin(angle) > 0. ? -1 : 1;
                    }
                    scale           = patch.circumference / std::hypot(nu * tw, nv * th);
                    angle           = std::atan2(-nv * th, nu * tw);
                    patch.seamless  = true;
                    patch.repeats_u = nu;
                    patch.repeats_v = nv;
                    patch.size      = params.size * scale;
                    patch.rotation  = angle * 360. / TwoPi;
                }
            }
        }
        if (params.edge_fade > 0.) {
            // Edges used by a single triangle of the patch are its border.
            std::map<std::pair<int, int>, int> edges;
            for (size_t i : members[id])
                for (int k = 0; k < 3; ++k) {
                    const int a = welded[facets.indices[i][k]], b = welded[facets.indices[i][(k + 1) % 3]];
                    ++edges[std::minmax(a, b)];
                }
            auto border   = std::make_shared<Border>();
            border->reach = params.edge_fade;
            for (const auto &[edge, count] : edges)
                if (count == 1)
                    border->add(facets.vertices[edge.first].cast<double>(), facets.vertices[edge.second].cast<double>());
            if (!border->lines.empty())
                patch.border = border;
        }
        patch.m[0] = std::cos(angle) / (scale * tw);
        patch.m[1] = std::sin(angle) / (scale * tw);
        patch.m[2] = -std::sin(angle) / (scale * th);
        patch.m[3] = std::cos(angle) / (scale * th);
    }
}

Vec2d Mapper::texture_coordinates(int patch_id, const Vec3d &p) const
{
    const Patch &patch = m_patches[patch_id];
    const Vec2d  d     = Vec2d(p.x(), p.y()) - patch.center;
    double       s, t;
    if (patch.kind == Kind::Top) {
        s = d.x();
        t = d.y();
    } else if (patch.wrap) {
        const double a = frac(std::atan2(d.y(), d.x()) / TwoPi) * ProfileBins;
        const int    i = std::min(int(a), ProfileBins - 1);
        s              = patch.flip * (patch.arc[i] + (a - i) * (patch.arc[i + 1] - patch.arc[i]));
        t              = p.z() - patch.z0;
    } else {
        s = d.dot(patch.tangent);
        t = p.z() - patch.z0;
    }
    s -= patch.shift.x();
    t -= patch.shift.y();
    return {patch.m[0] * s + patch.m[1] * t, patch.m[2] * s + patch.m[3] * t};
}

double Mapper::displacement(int patch_id, const Vec3d &p) const
{
    const Patch &patch = m_patches[patch_id];
    const Vec2d  uv    = this->texture_coordinates(patch_id, p);
    double       d     = m_tile.sample(uv.x(), uv.y());
    if (patch.kind == Kind::Top)
        d -= m_tile.max_value();
    return patch.border ? d * smooth(0., m_params.edge_fade, patch.border->distance(p)) : d;
}

double Mapper::steepest_overhang() const
{
    const Patch *patch = nullptr;
    for (const Patch &p : m_patches)
        if (p.kind == Kind::Wall) {
            patch = &p;
            break;
        }
    if (patch == nullptr)
        return 0.;
    std::vector<float> slopes;
    slopes.reserve(size_t(m_tile.cols()) * m_tile.rows());
    for (int y = 0; y < m_tile.rows(); ++y)
        for (int x = 0; x < m_tile.cols(); ++x) {
            const double du = (m_tile.at((x + 1) % m_tile.cols(), y) - m_tile.at(x, y)) * m_tile.cols();
            const double dv = (m_tile.at(x, (y + 1) % m_tile.rows()) - m_tile.at(x, y)) * m_tile.rows();
            slopes.emplace_back(float(du * patch->m[1] + dv * patch->m[3]));
        }
    const size_t nth = size_t(0.98 * (slopes.size() - 1));
    std::nth_element(slopes.begin(), slopes.begin() + nth, slopes.end());
    return std::atan(std::max(0.f, slopes[nth])) * 360. / TwoPi;
}

// -------------------------------------------------------------------------------------------------------------------

PreviewMesh::PreviewMesh(const indexed_triangle_set &facets, const Mapper &mapper, double detail, size_t max_triangles)
{
    // Share vertices inside a patch, but not between patches, as these move in different directions.
    indexed_triangle_set its;
    std::vector<int>     triangle_patch, vertex_patch;
    {
        const std::vector<int>             welded = weld(facets.vertices);
        std::map<std::pair<int, int>, int> ids;
        for (size_t i = 0; i < facets.indices.size(); ++i) {
            const int                   patch = mapper.triangle_patches()[i];
            stl_triangle_vertex_indices t;
            for (int k = 0; k < 3; ++k) {
                const int  v  = welded[facets.indices[i][k]];
                const auto it = ids.emplace(std::make_pair(patch, v), int(its.vertices.size()));
                if (it.second) {
                    its.vertices.emplace_back(facets.vertices[v]);
                    vertex_patch.emplace_back(patch);
                }
                t[k] = it.first->second;
            }
            if (t[0] == t[1] || t[1] == t[2] || t[0] == t[2])
                continue;
            its.indices.emplace_back(t);
            triangle_patch.emplace_back(patch);
        }
    }

    double area = 0.;
    for (const auto &t : its.indices)
        area += 0.5 * (its.vertices[t[1]] - its.vertices[t[0]]).cross(its.vertices[t[2]] - its.vertices[t[0]]).norm();
    const float max_edge = float(std::max(detail, std::sqrt(area / (0.15 * double(std::max<size_t>(max_triangles, 1000))))));

    // Split every edge that is too long in the middle, until none is left.
    for (int pass = 0; pass < 16; ++pass) {
        ankerl::unordered_dense::map<uint64_t, int> middles;
        middles.reserve(its.indices.size() * 2);
        auto                              middle = [&](int a, int b) {
            if (a > b)
                std::swap(a, b);
            if ((its.vertices[a] - its.vertices[b]).squaredNorm() <= max_edge * max_edge)
                return -1;
            const auto it = middles.emplace(uint64_t(uint32_t(a)) << 32 | uint32_t(b), int(its.vertices.size()));
            if (it.second) {
                const stl_vertex m = 0.5f * (its.vertices[a] + its.vertices[b]);
                its.vertices.emplace_back(m);
                vertex_patch.emplace_back(vertex_patch[a]);
            }
            return it.first->second;
        };
        std::vector<stl_triangle_vertex_indices> next;
        std::vector<int>                         next_patch;
        next.reserve(its.indices.size() * 2);
        auto add = [&](int a, int b, int c, int patch) {
            next.emplace_back(a, b, c);
            next_patch.emplace_back(patch);
        };
        bool changed = false;
        for (size_t i = 0; i < its.indices.size(); ++i) {
            stl_triangle_vertex_indices t     = its.indices[i];
            const int                   patch = triangle_patch[i];
            int                         m[3]  = {middle(t[0], t[1]), middle(t[1], t[2]), middle(t[2], t[0])};
            const int                   count = (m[0] >= 0) + (m[1] >= 0) + (m[2] >= 0);
            if (count == 0) {
                add(t[0], t[1], t[2], patch);
                continue;
            }
            changed = true;
            if (count == 3) {
                add(t[0], m[0], m[2], patch);
                add(m[0], t[1], m[1], patch);
                add(m[2], m[1], t[2], patch);
                add(m[0], m[1], m[2], patch);
                continue;
            }
            // Turn the triangle so that the first edge is split and, with two splits, the last is not.
            while (!(m[0] >= 0 && m[2] < 0)) {
                std::rotate(m, m + 1, m + 3);
                t = {t[1], t[2], t[0]};
            }
            if (count == 1) {
                add(t[0], m[0], t[2], patch);
                add(m[0], t[1], t[2], patch);
            } else {
                add(m[0], t[1], m[1], patch);
                if ((its.vertices[t[0]] - its.vertices[m[1]]).squaredNorm() < (its.vertices[m[0]] - its.vertices[t[2]]).squaredNorm()) {
                    add(t[0], m[0], m[1], patch);
                    add(t[0], m[1], t[2], patch);
                } else {
                    add(t[0], m[0], t[2], patch);
                    add(m[0], m[1], t[2], patch);
                }
            }
        }
        its.indices    = std::move(next);
        triangle_patch = std::move(next_patch);
        if (!changed)
            break;
    }

    m_relief_triangles = its.indices.size();
    m_base             = std::move(its.vertices);
    m_indices          = std::move(its.indices);
    m_patch            = std::move(vertex_patch);
    m_normals.assign(m_base.size(), Vec3f::Zero());
    for (const auto &t : m_indices) {
        const Vec3f n = (m_base[t[1]] - m_base[t[0]]).cross(m_base[t[2]] - m_base[t[0]]);
        for (int k = 0; k < 3; ++k)
            m_normals[t[k]] += n;
    }
    for (Vec3f &n : m_normals) {
        const float length = n.norm();
        n                  = length > 0.f ? Vec3f(n / length) : Vec3f::Zero();
    }

    // Close the step between the relief and the plain surface along the borders.
    ankerl::unordered_dense::map<uint64_t, int> edges;
    edges.reserve(m_indices.size() * 2);
    auto key = [](int a, int b) { return uint64_t(uint32_t(std::min(a, b))) << 32 | uint32_t(std::max(a, b)); };
    for (const auto &t : m_indices)
        for (int k = 0; k < 3; ++k)
            ++edges[key(t[k], t[(k + 1) % 3])];
    std::unordered_map<int, int> skirt_ids; // relief vertex to its pair of skirt vertices
    const int                    relief_vertices = int(m_base.size());
    auto                         skirt_id        = [&](int v) {
        const auto it = skirt_ids.emplace(v, relief_vertices + int(m_skirt.size()));
        if (it.second) {
            m_skirt.emplace_back(v, 1);
            m_skirt.emplace_back(v, 0);
        }
        return it.first->second;
    };
    for (size_t i = 0; i < m_relief_triangles; ++i) {
        const stl_triangle_vertex_indices t = m_indices[i];
        if (m_patch[t[0]] < 0)
            continue;
        for (int k = 0; k < 3; ++k)
            if (edges[key(t[k], t[(k + 1) % 3])] == 1) {
                const int a = skirt_id(t[k]), b = skirt_id(t[(k + 1) % 3]);
                m_indices.emplace_back(b, a, a + 1);
                m_indices.emplace_back(b, a + 1, b + 1);
            }
    }
}

void PreviewMesh::displace(const Mapper &mapper, float lift, std::vector<Vec3f> &positions, std::vector<Vec3f> &normals) const
{
    positions = m_base;
    tbb::parallel_for(tbb::blocked_range<size_t>(0, m_base.size(), 1024), [&](const tbb::blocked_range<size_t> &range) {
        for (size_t i = range.begin(); i < range.end(); ++i)
            positions[i] += m_normals[i] * (lift + (m_patch[i] >= 0 ? float(mapper.displacement(m_patch[i], m_base[i].cast<double>())) : 0.f));
    });
    positions.reserve(m_base.size() + m_skirt.size());
    for (const auto &[v, on_relief] : m_skirt)
        positions.emplace_back(on_relief ? positions[v] : m_base[v]);

    normals.assign(positions.size(), Vec3f::Zero());
    for (const auto &t : m_indices) {
        const Vec3f n = (positions[t[1]] - positions[t[0]]).cross(positions[t[2]] - positions[t[0]]);
        for (int k = 0; k < 3; ++k)
            normals[t[k]] += n;
    }
    for (Vec3f &n : normals) {
        const float length = n.norm();
        n                  = length > 0.f ? Vec3f(n / length) : Vec3f::UnitZ();
    }
}

std::vector<bool> outer_walls(const indexed_triangle_set &its)
{
    const size_t       count = its.indices.size();
    std::vector<bool>  out(count, false);
    std::vector<Vec3d> normals(count);
    std::vector<char>  wall(count, 0), open(count, 0);
    const auto         tree = AABBTreeIndirect::build_aabb_tree_over_indexed_triangle_set(its.vertices, its.indices);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, count, 256), [&](const tbb::blocked_range<size_t> &range) {
        for (size_t i = range.begin(); i < range.end(); ++i) {
            const Vec3d a = its.vertices[its.indices[i][0]].cast<double>(), b = its.vertices[its.indices[i][1]].cast<double>(),
                        c = its.vertices[its.indices[i][2]].cast<double>();
            normals[i]    = (b - a).cross(c - a); // twice the area
            const double length = normals[i].norm();
            if (length <= 0. || std::abs(normals[i].z()) >= 0.5 * length)
                continue;
            wall[i] = 1;
            // Nothing of the object is in front of an outer wall.
            const Vec3d direction = Vec3d(normals[i].x(), normals[i].y(), 0.).normalized();
            const Vec3d origin    = (a + b + c) / 3. + 1e-3 * normals[i] / length;
            igl::Hit    hit;
            open[i] = !AABBTreeIndirect::intersect_ray_first_hit(its.vertices, its.indices, tree, origin, direction, hit);
        }
    });
    // Recesses of an outer wall may face each other, so connected walls are judged as a whole.
    const auto          neighbors = its_face_neighbors(its);
    std::vector<char>   visited(count, 0);
    std::vector<size_t> region;
    for (size_t seed = 0; seed < count; ++seed) {
        if (!wall[seed] || visited[seed])
            continue;
        region.assign(1, seed);
        visited[seed]   = 1;
        double area = 0., open_area = 0.;
        for (size_t k = 0; k < region.size(); ++k) {
            const size_t i    = region[k];
            const double size = normals[i].norm();
            area += size;
            if (open[i])
                open_area += size;
            for (int edge = 0; edge < 3; ++edge)
                if (const int next = neighbors[i][edge]; next >= 0 && wall[next] && !visited[next]) {
                    visited[next] = 1;
                    region.emplace_back(size_t(next));
                }
        }
        if (open_area > 0.25 * area)
            for (size_t i : region)
                out[i] = true;
    }
    return out;
}

} // namespace Slic3r::SurfaceTexture
