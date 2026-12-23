// heliostat: register a full-disk solar timelapse on the limb.
//
// Each frame's disk centre is found by fitting the limb (so a disk clipped by
// the frame edge still gives the true centre).  The fit includes the limb's
// flattening, which atmospheric refraction causes near the horizon, and each
// frame is stretched along the flattened axis to make the disk round again.
// Field rotation is measured against a reference frame by correlating the disk
// in polar coordinates, and every frame is resampled so the disk centre sits
// exactly in the middle of the output.  The output is cropped to the area that
// all frames cover, and the aligned frames are also written as a looping GIF.
// Input can be PNG, TIFF or FITS, up to 32-bit integer or float samples.

#include <fitsio.h>
#include <png.h>
#include <tiffio.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using std::numbers::pi;

struct Options {
    std::vector<fs::path> inputs;
    fs::path out = "aligned";
    std::string gif = "sequence.gif";
    int delay = 100;
    double gif_scale = 1.0;
    bool no_rotate = false;
    bool no_refraction = false;
    int flatten_degree = 0;  // 0: don't flatten the disk's illumination
    std::optional<int> reference;
    bool no_normalize = false;
    bool native = false;  // write aligned frames in the input's format and sample type
    double prominence_boost = 0;  // 0: leave the region beyond the limb alone
    double disk_stretch = 0;      // 0: no tone curve on the disk
};

static const char* usage_text =
    "Usage: heliostat [OPTIONS] INPUT...\n"
    "\n"
    "Align full-disk solar image sequences on the limb, crop to the common area, and make a GIF\n"
    "\n"
    "  INPUT...             Input images (PNG, TIFF or FITS; colour is converted to grey), or a\n"
    "                       single directory holding them.\n"
    "                       Frames are ordered by file name; a single image works too.\n"
    "  -o, --out DIR        Output directory; a relative path is taken relative to the inputs'\n"
    "                       directory (default: aligned)\n"
    "      --gif NAME       Name of the GIF written into the output directory (default: sequence.gif)\n"
    "      --delay MS       Delay between GIF frames in milliseconds (GIF resolution is 10 ms)\n"
    "                       (default: 100)\n"
    "      --gif-scale F    Scale the GIF by this factor (aligned frames are always full size)\n"
    "                       (default: 1.0)\n"
    "      --no-rotate      Translation only: don't measure or correct field rotation\n"
    "      --no-refraction  Don't correct the limb's flattening (atmospheric refraction);\n"
    "                       it is still measured and logged\n"
    "      --flatten        Even out large-scale brightness variations across the disk\n"
    "                       (etalon sweet spot, flat-field residue, limb darkening); small\n"
    "                       features such as filaments and plage are left alone\n"
    "      --flatten-degree N  Polynomial degree of the brightness model, 1-8; implies\n"
    "                       --flatten (default: 6)\n"
    "      --reference N    Frame (0-based, in sorted order) whose orientation the others are\n"
    "                       rotated to; defaults to the middle frame\n"
    "      --no-normalize   Don't equalise disk brightness between GIF frames\n"
    "      --prominence-boost [F]  Brighten prominences and spicules beyond the limb by the\n"
    "                       fraction F above the sky background (default F: 0.2, i.e. 20%)\n"
    "      --disk-stretch [F]  Darken filaments and other dark disk features with a tone curve:\n"
    "                       below a knee k set by the disk's texture (about 0.9 of the local\n"
    "                       background), a pixel at fraction r becomes k(r/k)^(1+F); the\n"
    "                       texture, bright features and prominences are left alone\n"
    "                       (default F: 1.0)\n"
    "      --native         Write the aligned frames in each input's own format and sample type\n"
    "                       instead of 8/16-bit PNG.  FITS keeps its header; 32-bit data isn't\n"
    "                       cut to 16 bits (processing is in 32-bit float throughout)\n"
    "  -h, --help           Print help\n";

static Options parse_args(int argc, char** argv) {
    Options o;
    auto number = [](const std::string& flag, const std::string& v, auto parse) {
        try {
            size_t used = 0;
            auto r = parse(v, &used);
            if (used != v.size()) throw std::invalid_argument(v);
            return r;
        } catch (const std::logic_error&) {
            throw std::runtime_error("invalid value '" + v + "' for " + flag);
        }
    };
    auto to_int = [](const std::string& s, size_t* used) { return std::stoi(s, used); };
    auto to_double = [](const std::string& s, size_t* used) { return std::stod(s, used); };
    auto is_number = [](const char* s) {
        char* end = nullptr;
        std::strtod(s, &end);
        return end != s && *end == 0;
    };
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        // --option=value is accepted for any option taking a value.
        std::optional<std::string> inline_value;
        if (size_t eq = a.find('='); a.rfind("--", 0) == 0 && eq != std::string::npos) {
            inline_value = a.substr(eq + 1);
            a.resize(eq);
        }
        auto value = [&](int& i) -> std::string {
            if (inline_value) return *std::exchange(inline_value, std::nullopt);
            if (i + 1 >= argc) throw std::runtime_error(std::string(argv[i]) + " needs a value");
            return argv[++i];
        };
        if (a == "-h" || a == "--help") {
            std::fputs(usage_text, stdout);
            std::exit(0);
        } else if (a == "-o" || a == "--out") {
            o.out = value(i);
        } else if (a == "--gif") {
            o.gif = value(i);
        } else if (a == "--delay") {
            o.delay = number(a, value(i), to_int);
        } else if (a == "--gif-scale") {
            o.gif_scale = number(a, value(i), to_double);
        } else if (a == "--no-rotate") {
            o.no_rotate = true;
        } else if (a == "--no-refraction") {
            o.no_refraction = true;
        } else if (a == "--flatten") {
            if (o.flatten_degree == 0) o.flatten_degree = 6;
        } else if (a == "--flatten-degree") {
            o.flatten_degree = number(a, value(i), to_int);
            if (o.flatten_degree < 1 || o.flatten_degree > 8)
                throw std::runtime_error("--flatten-degree must be between 1 and 8");
        } else if (a == "--reference") {
            o.reference = number(a, value(i), to_int);
        } else if (a == "--no-normalize") {
            o.no_normalize = true;
        } else if (a == "--native") {
            o.native = true;
        } else if (a == "--prominence-boost") {
            // The fraction is optional: take the next argument only if it is a number.
            std::string v = inline_value || (i + 1 < argc && is_number(argv[i + 1])) ? value(i) : "0.2";
            o.prominence_boost = number(a, v, to_double);
            if (!(o.prominence_boost > 0)) throw std::runtime_error("--prominence-boost must be positive");
        } else if (a == "--disk-stretch") {
            std::string v = inline_value || (i + 1 < argc && is_number(argv[i + 1])) ? value(i) : "1.0";
            o.disk_stretch = number(a, v, to_double);
            if (!(o.disk_stretch > 0)) throw std::runtime_error("--disk-stretch must be positive");
        } else if (a.size() > 1 && a[0] == '-') {
            throw std::runtime_error("unknown option " + a + "\n\n" + usage_text);
        } else {
            o.inputs.emplace_back(a);
        }
        if (inline_value) throw std::runtime_error(a + " doesn't take a value");
    }
    if (o.inputs.empty()) throw std::runtime_error(std::string("no inputs given\n\n") + usage_text);
    if (o.delay < 0) throw std::runtime_error("--delay must not be negative");
    if (!(o.gif_scale > 0)) throw std::runtime_error("--gif-scale must be positive");
    return o;
}

/// Grayscale image as float on a 0..65535 scale; pixel centres at integer coordinates.
struct Img {
    int w = 0, h = 0;
    std::vector<float> d;

    float at(int x, int y) const { return d[size_t(y) * w + x]; }

    /// Bilinear sample; false if (x, y) falls outside the image.
    bool bilinear(double x, double y, float& out) const {
        if (x < 0 || y < 0 || x > w - 1 || y > h - 1) return false;
        int x0 = std::min(w - 2, int(x));
        int y0 = std::min(h - 2, int(y));
        float fx = float(x - x0), fy = float(y - y0);
        float a = at(x0, y0) * (1 - fx) + at(x0 + 1, y0) * fx;
        float b = at(x0, y0 + 1) * (1 - fx) + at(x0 + 1, y0 + 1) * fx;
        out = a * (1 - fy) + b * fy;
        return true;
    }

    /// Catmull-Rom bicubic sample with edge clamping.
    float bicubic(double x, double y) const {
        double xf = std::floor(x), yf = std::floor(y);
        auto wx = catmull_rom(float(x - xf));
        auto wy = catmull_rom(float(y - yf));
        int xi = int(xf), yi = int(yf);
        int cols[4];
        for (int i = 0; i < 4; ++i) cols[i] = std::clamp(xi - 1 + i, 0, w - 1);
        float acc = 0;
        for (int j = 0; j < 4; ++j) {
            const float* row = &d[size_t(std::clamp(yi - 1 + j, 0, h - 1)) * w];
            acc += wy[j] * (wx[0] * row[cols[0]] + wx[1] * row[cols[1]] + wx[2] * row[cols[2]] + wx[3] * row[cols[3]]);
        }
        return acc;
    }

    static std::array<float, 4> catmull_rom(float t) {
        float t2 = t * t, t3 = t2 * t;
        return {0.5f * (-t3 + 2 * t2 - t), 0.5f * (3 * t3 - 5 * t2 + 2), 0.5f * (-3 * t3 + 4 * t2 + t),
                0.5f * (t3 - t2)};
    }

    /// Two passes of a separable box blur of radius r (roughly Gaussian).
    Img smoothed(int r) const {
        Img a = *this, b{w, h, std::vector<float>(d.size())};
        const float norm = float(2 * r + 1);
        for (int pass = 0; pass < 2; ++pass) {
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    float s = 0;
                    for (int k = -r; k <= r; ++k) s += a.at(std::clamp(x + k, 0, w - 1), y);
                    b.d[size_t(y) * w + x] = s / norm;
                }
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    float s = 0;
                    for (int k = -r; k <= r; ++k) s += b.at(x, std::clamp(y + k, 0, h - 1));
                    a.d[size_t(y) * w + x] = s / norm;
                }
        }
        return a;
    }
};

enum class Format { png, tiff, fits };

/// How a file stores its samples, so --native can write an aligned frame back
/// the same way.  Images are held internally as `file value * scale`, which
/// puts the full range of integer data (or 0..1 / 0..65535 float data) on
/// 0..65535; that scale is undone on output.
struct Source {
    Format format = Format::png;
    int bits = 16;
    bool is_float = false;
    double scale = 1;
    double lo = 0, hi = 65535;  // file value range (infinite for float)
    float clip = 65535;         // internal level of a clipped pixel; infinite when unknown
    int fits_bitpix = 0;        // raw BITPIX (BZERO/BSCALE come along with the header)
    bool bottom_up = false;     // FITS rows stored bottom row first
    std::vector<std::pair<uint32_t, std::string>> tiff_tags;  // text tags copied to the output

    bool deep() const { return bits > 16 || is_float; }
    const char* describe() const {
        if (is_float) return bits == 64 ? "64-bit float" : "32-bit float";
        return bits == 32 ? "32-bit integer" : bits == 16 ? "16-bit" : "8-bit";
    }
};

struct Loaded {
    Img img;
    Source src;
};

/// Scale for float data, whose range isn't recorded anywhere reliable: data
/// normalised to 0..1 (Siril) or on a 16-bit scale (DSS and others) maps
/// straight to 0..65535 with clipping detectable; anything else is scaled by
/// its own maximum.
static void float_scale(Source& s, const std::vector<float>& d) {
    float mx = 0;
    for (float v : d) mx = std::max(mx, v);
    s.lo = -std::numeric_limits<double>::infinity();
    s.hi = std::numeric_limits<double>::infinity();
    if (mx <= 1.0f) {
        s.scale = 65535;
    } else if (mx <= 65535.0f) {
        s.scale = 1;
    } else {
        s.scale = 65535.0 / mx;
        s.clip = std::numeric_limits<float>::infinity();
    }
}

/// Scale for integer data covering lo..hi: hi lands on 65535.
static void int_scale(Source& s, double lo, double hi) {
    s.lo = lo;
    s.hi = hi;
    s.scale = 65535.0 / hi;
}

// libpng reports errors by longjmp, so these helpers keep every object with a
// destructor in the caller's frame and only touch it through references.
static const char* png_read_rows(FILE* f, std::vector<uint8_t>& buf, std::vector<png_bytep>& rows, int& w,
                                 int& h, int& bits) {
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) return "out of memory";
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_read_struct(&png, nullptr, nullptr);
        return "out of memory";
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_read_struct(&png, &info, nullptr);
        return "corrupt or unsupported PNG";
    }
    png_init_io(png, f);
    png_read_info(png, info);
    int ct = png_get_color_type(png, info);
    if (ct == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (png_get_bit_depth(png, info) < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (ct & PNG_COLOR_MASK_ALPHA) png_set_strip_alpha(png);
    if (ct == PNG_COLOR_TYPE_RGB || ct == PNG_COLOR_TYPE_RGB_ALPHA || ct == PNG_COLOR_TYPE_PALETTE)
        png_set_rgb_to_gray_fixed(png, 1, -1, -1);
    if (png_get_bit_depth(png, info) == 16) png_set_swap(png);
    png_read_update_info(png, info);
    w = int(png_get_image_width(png, info));
    h = int(png_get_image_height(png, info));
    bits = png_get_bit_depth(png, info);
    size_t rowbytes = png_get_rowbytes(png, info);
    buf.resize(rowbytes * h);
    rows.resize(h);
    for (int y = 0; y < h; ++y) rows[y] = buf.data() + y * rowbytes;
    png_read_image(png, rows.data());
    png_read_end(png, nullptr);
    png_destroy_read_struct(&png, &info, nullptr);
    return nullptr;
}

static const char* png_write_rows(FILE* f, int w, int h, int bits, std::vector<png_bytep>& rows) {
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) return "out of memory";
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_write_struct(&png, nullptr);
        return "out of memory";
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        return "PNG encoding failed";
    }
    png_init_io(png, f);
    png_set_IHDR(png, info, w, h, bits, PNG_COLOR_TYPE_GRAY, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
                 PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    if (bits == 16) png_set_swap(png);
    png_write_image(png, rows.data());
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    return nullptr;
}

struct File {
    FILE* f;
    File(const fs::path& p, const char* mode) : f(std::fopen(p.string().c_str(), mode)) {
        if (!f) throw std::runtime_error(p.string() + ": cannot open");
    }
    ~File() { std::fclose(f); }
};

static Loaded load_png(const fs::path& p) {
    File file(p, "rb");
    std::vector<uint8_t> buf;
    std::vector<png_bytep> rows;
    int w, h, bits;
    if (const char* err = png_read_rows(file.f, buf, rows, w, h, bits)) throw std::runtime_error(p.string() + ": " + err);
    Loaded l{Img{w, h, std::vector<float>(size_t(w) * h)}, Source{}};
    l.src.bits = bits;
    int_scale(l.src, 0, bits == 16 ? 65535 : 255);
    for (size_t i = 0; i < l.img.d.size(); ++i)
        l.img.d[i] = bits == 16 ? float(reinterpret_cast<const uint16_t*>(buf.data())[i]) : float(buf[i]) * 257.0f;
    return l;
}

constexpr float LUMA[3] = {0.2126f, 0.7152f, 0.0722f};  // Rec. 709 weights for colour input

/// Replace NaN and infinity (blank pixels in float data) with 0, then apply the scale.
static void finish_scale(Source& s, std::vector<float>& d) {
    for (float& v : d)
        if (!std::isfinite(v)) v = 0;
    if (s.is_float) float_scale(s, d);
    for (float& v : d) v = float(v * s.scale);
}

struct TiffCloser {
    TIFF* t;
    ~TiffCloser() { TIFFClose(t); }
};

// Text tags carried over to --native TIFF output.
constexpr uint32_t TIFF_TEXT_TAGS[] = {TIFFTAG_IMAGEDESCRIPTION, TIFFTAG_DATETIME, TIFFTAG_ARTIST, TIFFTAG_MAKE,
                                       TIFFTAG_MODEL};

static Loaded load_tiff(const fs::path& p) {
    TIFFSetWarningHandler(nullptr);
    TIFF* t = TIFFOpen(p.string().c_str(), "r");
    if (!t) throw std::runtime_error(p.string() + ": cannot read TIFF");
    TiffCloser closer{t};
    uint32_t w = 0, h = 0;
    uint16_t bps = 8, spp = 1, planar = PLANARCONFIG_CONTIG, fmt = SAMPLEFORMAT_UINT;
    TIFFGetField(t, TIFFTAG_IMAGEWIDTH, &w);
    TIFFGetField(t, TIFFTAG_IMAGELENGTH, &h);
    TIFFGetFieldDefaulted(t, TIFFTAG_BITSPERSAMPLE, &bps);
    TIFFGetFieldDefaulted(t, TIFFTAG_SAMPLESPERPIXEL, &spp);
    TIFFGetFieldDefaulted(t, TIFFTAG_PLANARCONFIG, &planar);
    TIFFGetFieldDefaulted(t, TIFFTAG_SAMPLEFORMAT, &fmt);
    const bool is_float = fmt == SAMPLEFORMAT_IEEEFP;
    const bool ok = fmt == SAMPLEFORMAT_UINT ? (bps == 8 || bps == 16 || bps == 32) : is_float && (bps == 32 || bps == 64);
    if (!ok || (spp != 1 && spp < 3))
        throw std::runtime_error(p.string() +
                                 ": unsupported TIFF samples; use 8/16/32-bit unsigned or 32/64-bit float, "
                                 "grayscale or RGB");
    if (TIFFIsTiled(t)) throw std::runtime_error(p.string() + ": tiled TIFF isn't supported");
    Loaded l{Img{int(w), int(h), std::vector<float>(size_t(w) * h)}, Source{}};
    Source& s = l.src;
    s.format = Format::tiff;
    s.bits = bps;
    s.is_float = is_float;
    for (uint32_t tag : TIFF_TEXT_TAGS) {
        const char* v = nullptr;
        if (TIFFGetField(t, tag, &v) && v) s.tiff_tags.emplace_back(tag, v);
    }
    std::vector<uint8_t> line(TIFFScanlineSize(t));
    auto sample = [&](size_t k) -> float {
        const uint8_t* b = line.data();
        switch (bps) {
            case 8: return b[k];
            case 16: return reinterpret_cast<const uint16_t*>(b)[k];
            case 32:
                return is_float ? reinterpret_cast<const float*>(b)[k] : float(reinterpret_cast<const uint32_t*>(b)[k]);
            default: return float(reinterpret_cast<const double*>(b)[k]);
        }
    };
    // Colour planes stored one after another are read plane by plane.
    const int colours = spp == 1 ? 1 : 3;
    const bool separate = planar == PLANARCONFIG_SEPARATE;
    for (int c = 0; c < (separate ? colours : 1); ++c)
        for (uint32_t y = 0; y < h; ++y) {
            if (TIFFReadScanline(t, line.data(), y, uint16_t(c)) < 0)
                throw std::runtime_error(p.string() + ": TIFF read error");
            float* row = &l.img.d[size_t(y) * w];
            for (uint32_t x = 0; x < w; ++x) {
                if (separate)
                    row[x] += (colours == 1 ? 1.0f : LUMA[c]) * sample(x);
                else if (colours == 1)
                    row[x] = sample(size_t(x) * spp);
                else
                    row[x] = LUMA[0] * sample(size_t(x) * spp) + LUMA[1] * sample(size_t(x) * spp + 1) +
                             LUMA[2] * sample(size_t(x) * spp + 2);
            }
        }
    if (!is_float) int_scale(s, 0, std::ldexp(1.0, bps) - 1);
    finish_scale(s, l.img.d);
    return l;
}

/// cfitsio reports errors through a status code; turn one into an exception.
static void fits_check(int status, const fs::path& p) {
    if (!status) return;
    char msg[FLEN_STATUS];
    fits_get_errstatus(status, msg);
    fits_clear_errmsg();
    throw std::runtime_error(p.string() + ": " + msg);
}

struct Fits {
    fitsfile* f = nullptr;
    ~Fits() {
        int st = 0;
        if (f) fits_close_file(f, &st);
    }
};

static Loaded load_fits(const fs::path& p) {
    Fits in;
    int st = 0, bitpix = 0, equiv = 0, naxis = 0;
    long naxes[3] = {1, 1, 1};
    fits_open_image(&in.f, p.string().c_str(), READONLY, &st);  // first HDU holding an image
    fits_get_img_param(in.f, 3, &bitpix, &naxis, naxes, &st);
    fits_get_img_equivtype(in.f, &equiv, &st);
    fits_check(st, p);
    if (naxis < 2 || naxis > 3 || (naxis == 3 && naxes[2] != 1 && naxes[2] != 3))
        throw std::runtime_error(p.string() + ": unsupported FITS image; expected 2D or a 3-plane colour cube");
    const long w = naxes[0], h = naxes[1], planes = naxis == 3 ? naxes[2] : 1;
    Loaded l{Img{int(w), int(h), std::vector<float>(size_t(w) * h)}, Source{}};
    Source& s = l.src;
    s.format = Format::fits;
    s.fits_bitpix = bitpix;
    // FITS stores the bottom row first unless the writer says otherwise (Siril's ROWORDER).
    char order[FLEN_VALUE] = "";
    int kst = 0;
    fits_read_key(in.f, TSTRING, "ROWORDER", order, nullptr, &kst);
    fits_clear_errmsg();
    s.bottom_up = kst != 0 || std::string(order) != "TOP-DOWN";
    switch (equiv) {  // the type once BZERO/BSCALE are applied
        case BYTE_IMG: s.bits = 8, int_scale(s, 0, 255); break;
        case SBYTE_IMG: s.bits = 8, int_scale(s, -128, 127); break;
        case USHORT_IMG: s.bits = 16, int_scale(s, 0, 65535); break;
        case SHORT_IMG: s.bits = 16, int_scale(s, -32768, 32767); break;
        case ULONG_IMG: s.bits = 32, int_scale(s, 0, 4294967295.0); break;
        case LONG_IMG: s.bits = 32, int_scale(s, -2147483648.0, 2147483647.0); break;
        case FLOAT_IMG: s.bits = 32, s.is_float = true; break;
        case DOUBLE_IMG: s.bits = 64, s.is_float = true; break;
        default: throw std::runtime_error(p.string() + ": 64-bit integer FITS isn't supported");
    }
    const size_t n = size_t(w) * h;
    std::vector<float> buf(n * planes);
    int anynul = 0;
    fits_read_img(in.f, TFLOAT, 1, LONGLONG(buf.size()), nullptr, buf.data(), &anynul, &st);
    fits_check(st, p);
    for (long y = 0; y < h; ++y) {
        const size_t from = size_t(s.bottom_up ? h - 1 - y : y) * w;
        for (long x = 0; x < w; ++x) {
            const size_t k = from + x;
            l.img.d[size_t(y) * w + x] =
                planes == 3 ? LUMA[0] * buf[k] + LUMA[1] * buf[n + k] + LUMA[2] * buf[2 * n + k] : buf[k];
        }
    }
    finish_scale(s, l.img.d);
    return l;
}

static std::string lower_ext(const fs::path& p) {
    std::string e = p.extension().string();
    std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return e;
}

/// Format by file extension; nullopt for anything that isn't an image heliostat reads.
static std::optional<Format> format_of(const fs::path& p) {
    std::string e = lower_ext(p);
    if (e == ".png") return Format::png;
    if (e == ".tif" || e == ".tiff") return Format::tiff;
    if (e == ".fits" || e == ".fit" || e == ".fts") return Format::fits;
    return std::nullopt;
}

static Loaded load(const fs::path& p) {
    Format f = format_of(p).value_or(Format::png);
    Loaded l = f == Format::tiff ? load_tiff(p) : f == Format::fits ? load_fits(p) : load_png(p);
    if (l.img.w < 16 || l.img.h < 16) throw std::runtime_error(p.string() + ": image too small");
    return l;
}

static void save_png(const fs::path& p, int w, int h, const std::vector<float>& d, bool eight_bit) {
    std::vector<uint8_t> buf(d.size() * (eight_bit ? 1 : 2));
    for (size_t i = 0; i < d.size(); ++i) {
        float v = std::clamp(d[i], 0.0f, 65535.0f);
        if (eight_bit)
            buf[i] = uint8_t(std::lround(v / 257.0f));
        else
            reinterpret_cast<uint16_t*>(buf.data())[i] = uint16_t(std::lround(v));
    }
    std::vector<png_bytep> rows(h);
    for (int y = 0; y < h; ++y) rows[y] = buf.data() + size_t(y) * w * (eight_bit ? 1 : 2);
    File file(p, "wb");
    if (const char* err = png_write_rows(file.f, w, h, eight_bit ? 8 : 16, rows))
        throw std::runtime_error("writing " + p.string() + ": " + err);
}

/// Internal value back to the file's own units, clamped to an integer type's range.
static double file_value(const Source& s, float v) {
    double x = v / s.scale;
    return s.is_float ? x : std::clamp(std::round(x), s.lo, s.hi);
}

/// Grayscale TIFF with the input's sample type, deflate-compressed.
static void save_tiff(const fs::path& p, int w, int h, const std::vector<float>& d, const Source& s) {
    TIFF* t = TIFFOpen(p.string().c_str(), "w");
    if (!t) throw std::runtime_error(p.string() + ": cannot create");
    TiffCloser closer{t};
    TIFFSetField(t, TIFFTAG_IMAGEWIDTH, uint32_t(w));
    TIFFSetField(t, TIFFTAG_IMAGELENGTH, uint32_t(h));
    TIFFSetField(t, TIFFTAG_BITSPERSAMPLE, uint16_t(s.bits));
    TIFFSetField(t, TIFFTAG_SAMPLESPERPIXEL, uint16_t(1));
    TIFFSetField(t, TIFFTAG_SAMPLEFORMAT, s.is_float ? SAMPLEFORMAT_IEEEFP : SAMPLEFORMAT_UINT);
    TIFFSetField(t, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_MINISBLACK);
    TIFFSetField(t, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
    TIFFSetField(t, TIFFTAG_COMPRESSION, COMPRESSION_ADOBE_DEFLATE);
    TIFFSetField(t, TIFFTAG_PREDICTOR, s.is_float ? PREDICTOR_FLOATINGPOINT : PREDICTOR_HORIZONTAL);
    TIFFSetField(t, TIFFTAG_ROWSPERSTRIP, TIFFDefaultStripSize(t, 0));
    TIFFSetField(t, TIFFTAG_SOFTWARE, "heliostat");
    for (auto& [tag, v] : s.tiff_tags) TIFFSetField(t, tag, v.c_str());
    std::vector<uint8_t> line(size_t(w) * s.bits / 8);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            double v = file_value(s, d[size_t(y) * w + x]);
            uint8_t* b = line.data();
            switch (s.bits) {
                case 8: b[x] = uint8_t(v); break;
                case 16: reinterpret_cast<uint16_t*>(b)[x] = uint16_t(v); break;
                case 32:
                    if (s.is_float)
                        reinterpret_cast<float*>(b)[x] = float(v);
                    else
                        reinterpret_cast<uint32_t*>(b)[x] = uint32_t(v);
                    break;
                default: reinterpret_cast<double*>(b)[x] = v;
            }
        }
        if (TIFFWriteScanline(t, line.data(), uint32_t(y), 0) < 0)
            throw std::runtime_error("writing " + p.string() + ": TIFF write error");
    }
    if (!TIFFFlush(t)) throw std::runtime_error("writing " + p.string() + ": TIFF write error");
}

/// FITS with the input's header (observation date, exposure, ...) and data
/// type; only the image size changes.
static void save_fits(const fs::path& p, const fs::path& from, int w, int h, const std::vector<float>& d,
                      const Source& s) {
    Fits in, out;
    int st = 0;
    long naxes[2] = {w, h};
    fits_open_image(&in.f, from.string().c_str(), READONLY, &st);
    fits_create_file(&out.f, ("!" + p.string()).c_str(), &st);  // '!' replaces an existing file
    fits_copy_header(in.f, out.f, &st);
    fits_resize_img(out.f, s.fits_bitpix, 2, naxes, &st);
    fits_check(st, p);
    // Keywords that no longer describe the data.
    for (const char* key : {"CHECKSUM", "DATASUM", "DATAMIN", "DATAMAX"}) {
        int kst = 0;
        fits_delete_key(out.f, key, &kst);
    }
    fits_clear_errmsg();
    fits_write_history(out.f, "heliostat: aligned on the limb, centred and cropped to the common area", &st);
    std::vector<double> buf(d.size());
    for (int y = 0; y < h; ++y) {
        const size_t to = size_t(s.bottom_up ? h - 1 - y : y) * w;
        for (int x = 0; x < w; ++x) buf[to + x] = file_value(s, d[size_t(y) * w + x]);
    }
    fits_write_img(out.f, TDOUBLE, 1, LONGLONG(buf.size()), buf.data(), &st);
    fits_close_file(out.f, &st);
    out.f = nullptr;
    fits_check(st, p);
}

/// Write an aligned frame: PNG at 8 or 16 bits to match the input, or with
/// --native in the input's own format and sample type.  Returns the path.
static fs::path save_aligned(const fs::path& dir, const fs::path& in, int w, int h, const std::vector<float>& d,
                             const Source& s, bool native) {
    const bool png = !native || s.format == Format::png;
    fs::path p = png ? dir / in.stem().replace_extension(".png") : dir / in.filename();
    if (fs::exists(p) && fs::equivalent(p, in))
        throw std::runtime_error(p.string() + ": output would overwrite its input; choose another --out");
    if (png)
        save_png(p, w, h, d, s.bits == 8);
    else if (s.format == Format::tiff)
        save_tiff(p, w, h, d, s);
    else
        save_fits(p, in, w, h, d, s);
    return p;
}

template <class T>
static T median(std::vector<T> v) {
    auto mid = v.begin() + v.size() / 2;
    std::nth_element(v.begin(), mid, v.end());
    return *mid;
}

/// Otsu threshold over a 1024-bin histogram spanning the data's range.
static float otsu(const Img& img) {
    constexpr int BINS = 1024;
    auto [lo_it, hi_it] = std::minmax_element(img.d.begin(), img.d.end());
    float lo = *lo_it;
    float bin_w = std::max(1e-6f, (*hi_it - lo) / BINS);
    std::array<uint64_t, BINS> hist{};
    for (float v : img.d) hist[std::min(BINS - 1, int((v - lo) / bin_w))]++;
    double total = double(img.d.size()), sum_all = 0;
    for (int i = 0; i < BINS; ++i) sum_all += double(i) * hist[i];
    double w0 = 0, sum0 = 0, best = -1;
    int best_t = 0;
    for (int t = 0; t < BINS; ++t) {
        w0 += hist[t];
        sum0 += double(t) * hist[t];
        double w1 = total - w0;
        if (w0 == 0 || w1 == 0) continue;
        double m0 = sum0 / w0, m1 = (sum_all - sum0) / w1;
        double between = w0 * w1 * (m0 - m1) * (m0 - m1);
        if (between > best) {
            best = between;
            best_t = t;
        }
    }
    return lo + float(best_t + 1) * bin_w;
}

struct Circle {
    double cx, cy, r;
};

struct Point {
    double x, y;
};

/// Limb model: radius about (cx, cy) as a function of the angle phi (image
/// coordinates, y down), r(phi) = r + c2 cos 2phi + s2 sin 2phi.  That is an
/// ellipse to first order in its flattening; the neglected terms are about
/// (a - b)^2 / r, 0.02 px for a 1% flattened 880 px disk.
struct Limb {
    double cx, cy, r, c2 = 0, s2 = 0;

    double radius(double phi) const { return r + c2 * std::cos(2 * phi) + s2 * std::sin(2 * phi); }
    double major() const { return r + std::hypot(c2, s2); }
    double minor() const { return r - std::hypot(c2, s2); }
    /// (a - b) / a
    double flattening() const { return (major() - minor()) / major(); }
    /// Direction of the minor axis in image coordinates, radians in [0, pi).
    double minor_angle() const { return std::fmod(0.5 * std::atan2(s2, c2) + 1.5 * pi, pi); }
};

/// Maps output coordinates (relative to the disk centre) to source pixel
/// positions: applies the frame's field rotation, then (when unflattening)
/// squeezes along the limb's minor axis by b/a, so the output disk is round
/// with radius a.
struct Mapping {
    double cx, cy, cr, sr, ux, uy, squeeze;

    Mapping(const Limb& l, double rot, bool unflatten)
        : cx(l.cx), cy(l.cy), cr(std::cos(rot)), sr(std::sin(rot)), ux(std::cos(l.minor_angle())),
          uy(std::sin(l.minor_angle())), squeeze(unflatten ? l.minor() / l.major() - 1 : 0) {}

    void to_source(double x, double y, double& sx, double& sy) const {
        double px = x * cr - y * sr, py = x * sr + y * cr;
        double along = (px * ux + py * uy) * squeeze;
        sx = cx + px + along * ux;
        sy = cy + py + along * uy;
    }
};

constexpr int RAYS = 1440;

/// Find limb points along radial rays: the steepest outward intensity drop
/// within half_window of the current limb estimate, to sub-sample precision.
/// Rays whose search window leaves the frame are skipped, as are weak edges.
static std::vector<Point> limb_points(const Img& s, const Limb& c, double half_window) {
    constexpr double STEP = 0.5;
    const int n = int(std::ceil(2 * half_window / STEP)) + 1;
    struct Found {
        double x, y;
        float strength;
    };
    std::vector<Found> found;
    std::vector<float> prof(n);
    for (int k = 0; k < RAYS; ++k) {
        double th = 2 * pi * k / RAYS, dx = std::cos(th), dy = std::sin(th);
        double r0 = c.radius(th) - half_window;
        bool inside = true;
        for (int i = 0; i < n && inside; ++i) {
            double rho = r0 + i * STEP;
            inside = s.bilinear(c.cx + rho * dx, c.cy + rho * dy, prof[i]);
        }
        if (!inside) continue;
        int bi = 0;
        float bd = 0;
        for (int i = 1; i < n - 1; ++i) {
            float d = prof[i - 1] - prof[i + 1];
            if (d > bd) {
                bd = d;
                bi = i;
            }
        }
        if (bi < 2 || bi > n - 3) continue;
        float dm = prof[bi - 2] - prof[bi], dp = prof[bi] - prof[bi + 2];
        float denom = dm - 2 * bd + dp;
        float off = std::abs(denom) > 1e-6f ? 0.5f * (dm - dp) / denom : 0.0f;
        double rho = r0 + (bi + std::clamp(off, -0.5f, 0.5f)) * STEP;
        found.push_back({c.cx + rho * dx, c.cy + rho * dy, bd});
    }
    std::vector<Point> pts;
    if (found.empty()) return pts;
    std::vector<float> strengths;
    for (auto& f : found) strengths.push_back(f.strength);
    float med = median(std::move(strengths));
    for (auto& f : found)
        if (f.strength >= 0.4f * med) pts.push_back({f.x, f.y});
    return pts;
}

/// 3x3 linear solve by Cramer's rule.
static std::optional<std::array<double, 3>> solve3(const std::array<std::array<double, 3>, 3>& a,
                                                   const std::array<double, 3>& b) {
    auto det = [](const std::array<std::array<double, 3>, 3>& m) {
        return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
               m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    };
    double d = det(a);
    if (std::abs(d) < 1e-12) return std::nullopt;
    std::array<double, 3> out;
    for (int i = 0; i < 3; ++i) {
        auto m = a;
        for (int row = 0; row < 3; ++row) m[row][i] = b[row];
        out[i] = det(m) / d;
    }
    return out;
}

/// Algebraic (Kåsa) circle fit followed by a few Gauss-Newton steps on the
/// geometric distance.
static std::optional<Circle> fit_circle(const std::vector<Point>& pts) {
    if (pts.size() < 10) return std::nullopt;
    double n = double(pts.size()), mx = 0, my = 0;
    for (auto& p : pts) {
        mx += p.x;
        my += p.y;
    }
    mx /= n;
    my /= n;
    double suu = 0, svv = 0, suv = 0, suuu = 0, svvv = 0, suvv = 0, svuu = 0;
    for (auto& p : pts) {
        double u = p.x - mx, v = p.y - my;
        suu += u * u;
        svv += v * v;
        suv += u * v;
        suuu += u * u * u;
        svvv += v * v * v;
        suvv += u * v * v;
        svuu += v * u * u;
    }
    double det = suu * svv - suv * suv;
    if (std::abs(det) < 1e-12) return std::nullopt;
    double b1 = 0.5 * (suuu + suvv), b2 = 0.5 * (svvv + svuu);
    double uc = (b1 * svv - b2 * suv) / det, vc = (suu * b2 - suv * b1) / det;
    Circle c{uc + mx, vc + my, std::sqrt(uc * uc + vc * vc + (suu + svv) / n)};

    for (int it = 0; it < 10; ++it) {
        // J^T J and J^T r for residual d_i - r, unknowns (cx, cy, r)
        std::array<std::array<double, 3>, 3> jtj{};
        std::array<double, 3> jtr{};
        for (auto& p : pts) {
            double dx = p.x - c.cx, dy = p.y - c.cy;
            double d = std::max(1e-9, std::sqrt(dx * dx + dy * dy));
            double j[3] = {-dx / d, -dy / d, -1.0};
            double res = d - c.r;
            for (int a = 0; a < 3; ++a) {
                jtr[a] -= j[a] * res;
                for (int b = 0; b < 3; ++b) jtj[a][b] += j[a] * j[b];
            }
        }
        auto step = solve3(jtj, jtr);
        if (!step) return std::nullopt;
        c.cx += (*step)[0];
        c.cy += (*step)[1];
        c.r += (*step)[2];
        if (std::max({std::abs((*step)[0]), std::abs((*step)[1]), std::abs((*step)[2])}) < 1e-6) break;
    }
    return c;
}

struct Fit {
    Circle c;
    double rms;
    size_t npts;
};

/// Fit with iterative 3-sigma (MAD-based) outlier rejection, which drops
/// prominences, sunspots near the limb and similar.
static std::optional<Fit> robust_fit(const std::vector<Point>& pts) {
    auto resid = [](Circle c, Point p) { return std::hypot(p.x - c.cx, p.y - c.cy) - c.r; };
    std::vector<Point> keep = pts;
    auto c = fit_circle(keep);
    if (!c) return std::nullopt;
    for (int it = 0; it < 5; ++it) {
        std::vector<double> res;
        for (auto& p : pts) res.push_back(std::abs(resid(*c, p)));
        double lim = 3 * 1.4826 * std::max(0.05, median(std::move(res)));
        std::vector<Point> next;
        for (auto& p : pts)
            if (std::abs(resid(*c, p)) <= lim) next.push_back(p);
        if (next.size() == keep.size()) break;
        keep = std::move(next);
        c = fit_circle(keep);
        if (!c) return std::nullopt;
    }
    double ss = 0;
    for (auto& p : keep) ss += resid(*c, p) * resid(*c, p);
    return Fit{*c, std::sqrt(ss / keep.size()), keep.size()};
}

/// Solve a small dense linear system by Gaussian elimination with partial
/// pivoting; false if it is singular.
template <size_t N>
static bool solve(std::array<std::array<double, N>, N> a, std::array<double, N> b, int n, std::array<double, N>& x) {
    for (int col = 0; col < n; ++col) {
        int piv = col;
        for (int r = col + 1; r < n; ++r)
            if (std::abs(a[r][col]) > std::abs(a[piv][col])) piv = r;
        if (std::abs(a[piv][col]) < 1e-12) return false;
        std::swap(a[piv], a[col]);
        std::swap(b[piv], b[col]);
        for (int r = col + 1; r < n; ++r) {
            double f = a[r][col] / a[col][col];
            for (int c = col; c < n; ++c) a[r][c] -= f * a[col][c];
            b[r] -= f * b[col];
        }
    }
    for (int r = n - 1; r >= 0; --r) {
        double v = b[r];
        for (int c = r + 1; c < n; ++c) v -= a[r][c] * x[c];
        x[r] = v / a[r][r];
    }
    return true;
}

/// Least-squares fit of the limb model, linearised about the current centre
/// and iterated: each point's distance d from the centre at angle phi is
/// modelled as r + dx cos phi + dy sin phi + c2 cos 2phi + s2 sin 2phi, where
/// (dx, dy) is the correction to the centre.
static std::optional<Limb> fit_limb(const std::vector<Point>& pts, Limb l) {
    if (pts.size() < 10) return std::nullopt;
    for (int it = 0; it < 50; ++it) {
        std::array<std::array<double, 5>, 5> ata{};
        std::array<double, 5> atb{}, x{};
        for (auto& p : pts) {
            double dx = p.x - l.cx, dy = p.y - l.cy, d = std::hypot(dx, dy), phi = std::atan2(dy, dx);
            double f[5] = {1, std::cos(phi), std::sin(phi), std::cos(2 * phi), std::sin(2 * phi)};
            for (int a = 0; a < 5; ++a) {
                atb[a] += f[a] * d;
                for (int b = 0; b < 5; ++b) ata[a][b] += f[a] * f[b];
            }
        }
        if (!solve(ata, atb, 5, x)) return std::nullopt;
        l = Limb{l.cx + x[1], l.cy + x[2], x[0], x[3], x[4]};
        if (std::hypot(x[1], x[2]) < 1e-6) break;
    }
    return l;
}

struct LimbFit {
    Limb l;
    double rms;
    size_t npts;
};

/// fit_limb with the same iterative 3-sigma (MAD-based) outlier rejection as
/// robust_fit.
static std::optional<LimbFit> robust_limb(const std::vector<Point>& pts, Limb init) {
    auto resid = [](const Limb& l, Point p) {
        return std::hypot(p.x - l.cx, p.y - l.cy) - l.radius(std::atan2(p.y - l.cy, p.x - l.cx));
    };
    std::vector<Point> keep = pts;
    auto l = fit_limb(keep, init);
    if (!l) return std::nullopt;
    for (int it = 0; it < 5; ++it) {
        std::vector<double> res;
        for (auto& p : pts) res.push_back(std::abs(resid(*l, p)));
        double lim = 3 * 1.4826 * std::max(0.05, median(std::move(res)));
        std::vector<Point> next;
        for (auto& p : pts)
            if (std::abs(resid(*l, p)) <= lim) next.push_back(p);
        if (next.size() == keep.size()) break;
        keep = std::move(next);
        l = fit_limb(keep, *l);
        if (!l) return std::nullopt;
    }
    double ss = 0;
    for (auto& p : keep) ss += resid(*l, p) * resid(*l, p);
    return LimbFit{*l, std::sqrt(ss / keep.size()), keep.size()};
}

static LimbFit find_disk(const Img& s) {
    // Work on log intensity: a brightness gradient across the disk (haze,
    // uneven illumination) becomes a constant offset, so neither the threshold
    // nor the limb's edge strength depends on how bright that side of the disk is.
    Img lg{s.w, s.h, std::vector<float>(s.d.size())};
    for (size_t i = 0; i < s.d.size(); ++i) lg.d[i] = std::log(std::max(s.d[i], 0.0f) + 64.0f);
    // Initial guess from a thresholded mask: centroid and equivalent radius.
    float t = otsu(lg);
    double n = 0, sx = 0, sy = 0;
    for (int y = 0; y < lg.h; ++y)
        for (int x = 0; x < lg.w; ++x)
            if (lg.at(x, y) > t) {
                n += 1;
                sx += x;
                sy += y;
            }
    if (n < 100) throw std::runtime_error("no solar disk found");
    // A circle first, from the rough guess; then the flattened limb model,
    // with the final edge search following the fitted shape.
    double r = std::sqrt(n / pi);
    auto circle = robust_fit(limb_points(lg, Limb{sx / n, sy / n, r}, 0.3 * r));
    if (!circle) throw std::runtime_error("limb fit failed");
    std::optional<LimbFit> fit{LimbFit{Limb{circle->c.cx, circle->c.cy, circle->c.r}, circle->rms, circle->npts}};
    for (double hw : {25.0, 8.0}) {
        fit = robust_limb(limb_points(lg, fit->l, hw), fit->l);
        if (!fit) throw std::runtime_error("limb fit failed");
    }
    return *fit;
}

constexpr int PA = 1440;  // angular bins (0.25 deg)
constexpr int PR = 160;   // radial samples

/// Disk interior unwrapped to polar coordinates and high-passed (slow
/// angular trends removed ring by ring) so only fine structure drives the
/// rotation correlation.  Layout: [angle][radius].
static std::vector<float> polar_profile(const Img& s, const Mapping& m, double radius) {
    constexpr int HALF = 30;
    std::vector<float> out(size_t(PA) * PR);
    std::vector<float> ring(PA);
    std::vector<double> cs(3 * PA + 1);
    for (int i = 0; i < PR; ++i) {
        double rho = radius * (0.25 + 0.65 * i / (PR - 1));
        for (int a = 0; a < PA; ++a) {
            double th = 2 * pi * a / PA, sx, sy;
            float v = 0;
            m.to_source(rho * std::cos(th), rho * std::sin(th), sx, sy);
            s.bilinear(sx, sy, v);
            ring[a] = v;
        }
        // Prefix sums over three copies of the ring give a circular moving average.
        cs[0] = 0;
        for (int k = 0; k < 3 * PA; ++k) cs[k + 1] = cs[k] + ring[k % PA];
        double ss = 0;
        for (int a = 0; a < PA; ++a) {
            float hp = ring[a] - float((cs[a + PA + HALF + 1] - cs[a + PA - HALF]) / (2 * HALF + 1));
            out[size_t(a) * PR + i] = hp;
            ss += double(hp) * hp;
        }
        float sd = std::max(1e-6f, float(std::sqrt(ss / PA)));
        for (int a = 0; a < PA; ++a) out[size_t(a) * PR + i] /= sd;
    }
    return out;
}

/// Rotation of cur relative to ref in radians (positive = a feature at angle
/// phi in the reference is found at phi + rot in cur), and the peak
/// normalised correlation.
static std::pair<double, double> measure_rotation(const std::vector<float>& ref, const std::vector<float>& cur) {
    constexpr int MAXS = 60;  // +-15 degrees
    const size_t n = size_t(PA) * PR;
    std::vector<double> cs(2 * MAXS + 1);
    for (int j = 0; j <= 2 * MAXS; ++j) {
        size_t m = size_t(((j - MAXS) % PA + PA) % PA) * PR;
        double acc = 0;
        for (size_t k = 0; k < n - m; ++k) acc += double(ref[k] * cur[k + m]);
        for (size_t k = n - m; k < n; ++k) acc += double(ref[k] * cur[k + m - n]);
        cs[j] = acc / n;
    }
    int bi = int(std::max_element(cs.begin(), cs.end()) - cs.begin());
    double bc = cs[bi], s = bi - MAXS;
    if (bi > 0 && bi < 2 * MAXS) {
        double l = cs[bi - 1], r = cs[bi + 1], denom = l - 2 * bc + r;
        if (std::abs(denom) > 1e-12) s += std::clamp(0.5 * (l - r) / denom, -0.5, 0.5);
    }
    return {s * 2 * pi / PA, bc};
}

static float disk_median(const Img& img, const Limb& c) {
    std::vector<float> v;
    double r2 = (0.7 * c.r) * (0.7 * c.r);
    for (int y = 0; y < img.h; y += 2)
        for (int x = 0; x < img.w; x += 2)
            if ((x - c.cx) * (x - c.cx) + (y - c.cy) * (y - c.cy) < r2) v.push_back(img.at(x, y));
    return median(std::move(v));
}

/// Solve the dense n x n system a x = b (row-major) by Gaussian elimination
/// with partial pivoting; false if it is singular.
static bool solve_dense(std::vector<double> a, std::vector<double> b, std::vector<double>& x) {
    const size_t n = b.size();
    for (size_t col = 0; col < n; ++col) {
        size_t piv = col;
        for (size_t r = col + 1; r < n; ++r)
            if (std::abs(a[r * n + col]) > std::abs(a[piv * n + col])) piv = r;
        if (std::abs(a[piv * n + col]) < 1e-12) return false;
        for (size_t c = 0; c < n; ++c) std::swap(a[piv * n + c], a[col * n + c]);
        std::swap(b[piv], b[col]);
        for (size_t r = col + 1; r < n; ++r) {
            double f = a[r * n + col] / a[col * n + col];
            for (size_t c = col; c < n; ++c) a[r * n + c] -= f * a[col * n + c];
            b[r] -= f * b[col];
        }
    }
    x.assign(n, 0);
    for (size_t r = n; r-- > 0;) {
        double v = b[r];
        for (size_t c = r + 1; c < n; ++c) v -= a[r * n + c] * x[c];
        x[r] = v / a[r * n + r];
    }
    return true;
}

/// Smooth model of the disk's large-scale brightness: a 2D polynomial in
/// u = (x - cx) / R, v = (y - cy) / R, scaled so its median over the disk is 1.
/// Beyond 0.95 R it takes the value at 0.95 R along the same ray, so the limb
/// and prominences get the correction of the disk edge next to them rather
/// than an extrapolated one.
struct Illumination {
    int degree = 0;  // 0: no model
    double cx = 0, cy = 0, radius = 1, edge = 1;
    std::vector<double> coef;
    double lo = 1, hi = 1;  // model range over the fitted blocks

    double eval(double u, double v) const {
        double up[9], vp[9];
        up[0] = vp[0] = 1;
        for (int k = 1; k <= degree; ++k) {
            up[k] = up[k - 1] * u;
            vp[k] = vp[k - 1] * v;
        }
        double sum = 0;
        size_t t = 0;
        for (int i = 0; i <= degree; ++i)
            for (int j = 0; i + j <= degree; ++j) sum += coef[t++] * up[i] * vp[j];
        return sum;
    }

    double at(double x, double y) const {
        double dx = x - cx, dy = y - cy, d = std::hypot(dx, dy);
        if (d > edge) {
            dx *= edge / d;
            dy *= edge / d;
        }
        return eval(dx / radius, dy / radius);
    }
};

/// Fit the illumination model.  The disk is cut into blocks about R/16 on a
/// side and each block's median taken, which ignores fine structure; the
/// polynomial is then fitted to the block medians with iterative 3-sigma
/// rejection, so blocks dominated by plage or filaments drop out.
static Illumination fit_illumination(const Img& img, const Limb& l, int degree) {
    Illumination m;
    m.degree = degree;
    m.cx = l.cx;
    m.cy = l.cy;
    m.radius = l.major();
    m.edge = 0.95 * l.minor();
    const int bs = std::max(16, int(m.radius / 16));
    const double e2 = m.edge * m.edge;
    struct Block {
        double u, v, value;
    };
    std::vector<Block> blocks;
    std::vector<float> vals;
    for (int by = 0; by < img.h; by += bs)
        for (int bx = 0; bx < img.w; bx += bs) {
            vals.clear();
            double su = 0, sv = 0;
            int area = 0;
            for (int y = by; y < std::min(img.h, by + bs); ++y)
                for (int x = bx; x < std::min(img.w, bx + bs); ++x) {
                    ++area;
                    double dx = x - l.cx, dy = y - l.cy;
                    if (dx * dx + dy * dy < e2) {
                        vals.push_back(img.at(x, y));
                        su += dx;
                        sv += dy;
                    }
                }
            if (vals.size() * 2 < size_t(area)) continue;
            double n = double(vals.size());
            blocks.push_back({su / n / m.radius, sv / n / m.radius, double(median(vals))});
        }
    const size_t nt = size_t(degree + 1) * (degree + 2) / 2;
    if (blocks.size() < 3 * nt) throw std::runtime_error("disk too small for --flatten-degree " + std::to_string(degree));

    auto terms = [&](double u, double v, std::vector<double>& f) {
        f.clear();
        for (int i = 0; i <= degree; ++i)
            for (int j = 0; i + j <= degree; ++j) f.push_back(std::pow(u, i) * std::pow(v, j));
    };
    std::vector<char> keep(blocks.size(), 1);
    std::vector<double> f;
    for (int it = 0; it < 10; ++it) {
        std::vector<double> ata(nt * nt, 0), atb(nt, 0);
        for (size_t k = 0; k < blocks.size(); ++k) {
            if (!keep[k]) continue;
            terms(blocks[k].u, blocks[k].v, f);
            for (size_t a = 0; a < nt; ++a) {
                atb[a] += f[a] * blocks[k].value;
                for (size_t b = 0; b < nt; ++b) ata[a * nt + b] += f[a] * f[b];
            }
        }
        if (!solve_dense(ata, atb, m.coef)) throw std::runtime_error("brightness model fit failed");
        // Reject on relative residuals, so bright and dark areas count alike.
        std::vector<double> res(blocks.size());
        std::vector<double> kept_res;
        for (size_t k = 0; k < blocks.size(); ++k) {
            double p = m.eval(blocks[k].u, blocks[k].v);
            res[k] = (blocks[k].value - p) / std::max(1e-6, std::abs(p));
            if (keep[k]) kept_res.push_back(std::abs(res[k]));
        }
        double lim = 3 * 1.4826 * std::max(1e-4, median(kept_res));
        bool changed = false;
        for (size_t k = 0; k < blocks.size(); ++k) {
            char now = std::abs(res[k]) <= lim;
            changed |= now != keep[k];
            keep[k] = now;
        }
        if (!changed) break;
    }
    std::vector<double> model;
    for (auto& b : blocks) model.push_back(m.eval(b.u, b.v));
    double norm = median(model);
    if (!(norm > 0)) throw std::runtime_error("brightness model fit failed");
    for (auto& c : m.coef) c /= norm;
    auto [lo, hi] = std::minmax_element(model.begin(), model.end());
    m.lo = *lo / norm;
    m.hi = *hi / norm;
    return m;
}

/// The limb's brightness profile: the median over all directions (so
/// prominences and filaments don't count) in 1-pixel bins of distance from
/// the fitted limb, from `in` pixels inside it to `out` beyond, forced to
/// fall outward.  Also the sky level, from well clear of the limb.
struct LimbProfile {
    const Limb& l;
    int in, out = 60;
    double inner2;  // squared radius inside which pixels are deeper than the profile
    float sky = 0;
    std::vector<double> level;

    LimbProfile(const Img& img, const Limb& limb, int in_px) : l(limb), in(in_px) {
        double inner = l.minor() - in - 1;
        inner2 = inner * inner;
        std::vector<float> s;
        for (double margin : {0.1, 0.03}) {  // nearer in if the frame is tight
            for (int y = 0; y < img.h; y += 2)
                for (int x = 0; x < img.w; x += 2)
                    if (!deep(x, y) && beyond(x, y) > margin * l.r) s.push_back(img.at(x, y));
            if (s.size() >= 1000) break;
            s.clear();
        }
        if (!s.empty()) sky = median(std::move(s));
        std::vector<std::vector<float>> bins(in + out);
        for (int y = 0; y < img.h; ++y)
            for (int x = 0; x < img.w; ++x)
                if (!deep(x, y)) {
                    int b = int(std::floor(beyond(x, y))) + in;
                    if (b >= 0 && b < in + out) bins[b].push_back(img.at(x, y));
                }
        double prev = std::numeric_limits<double>::infinity();
        for (auto& bin : bins) level.push_back(prev = std::min(prev, bin.empty() ? prev : median(std::move(bin))));
    }

    /// Distance outside the limb, pixels.
    double beyond(int x, int y) const {
        double dx = x - l.cx, dy = y - l.cy;
        return std::hypot(dx, dy) - l.radius(std::atan2(dy, dx));
    }
    bool deep(int x, int y) const { return (x - l.cx) * (x - l.cx) + (y - l.cy) * (y - l.cy) < inner2; }
    bool usable() const { return std::isfinite(level[0]) && level[0] > sky; }

    /// Profile level at distance d, interpolated between bin centres and held
    /// constant past either end.
    double at(double d) const {
        double t = std::clamp(d + in - 0.5, 0.0, double(in + out - 1));
        int b = std::min(int(t), in + out - 2);
        return level[b] + (t - b) * (level[b + 1] - level[b]);
    }
    /// How far the profile has fallen from the disk level towards the sky: 0..1.
    double sky_like(double d) const { return std::clamp(1 - (at(d) - sky) / (level[0] - sky), 0.0, 1.0); }
};

/// Brighten everything beyond the limb (prominences, spicules) by `gain`
/// relative to the sky background: v -> sky + (v - sky) * (1 + gain * w).
/// The weight w follows the limb's profile: 0 on the disk, rising through the
/// seeing-blurred edge, 1 in the sky.  A prominence crossing the edge then
/// gets no seam where the boost starts, and the disk gets no bright rim.
static void boost_prominences(Img& img, const Limb& l, double gain) {
    LimbProfile prof(img, l, std::max(12, int(l.r / 60)));
    if (!prof.usable()) return;  // no edge to speak of
    for (int y = 0; y < img.h; ++y)
        for (int x = 0; x < img.w; ++x) {
            if (prof.deep(x, y)) continue;
            float& v = img.d[size_t(y) * img.w + x];
            v = prof.sky + (v - prof.sky) * float(1 + gain * prof.sky_like(prof.beyond(x, y)));
        }
}

/// Deepen the disk's dark features (filaments) with a tone curve on each
/// pixel's ratio r to its local background.  Below a knee k two standard
/// deviations of the disk's texture under the background, r -> k (r/k)^(1+s):
/// at strength s = 1 and k = 0.9, a filament at 0.6 goes to 0.4.  The
/// texture's normal scatter, plage and other bright features are left alone,
/// so nothing clips.  The
/// background is the illumination model times the disk's median, carried
/// through the limb darkening by the limb's median profile, so an uneven disk
/// doesn't decide what counts as dark.  The effect fades out
/// before the limb's steep edge, where a fraction of a pixel's error in the
/// limb fit would read as a dark feature; prominences are untouched.
static void stretch_disk(Img& img, const Limb& l, const Illumination& illum, bool flattened, double strength) {
    Img norm = img;
    if (!flattened)
        for (int y = 0; y < img.h; ++y)
            for (int x = 0; x < img.w; ++x) norm.d[size_t(y) * img.w + x] /= float(illum.at(x, y));
    // The profile starts at 0.95 R, where the illumination model stops
    // following the disk, and carries the background on through the limb
    // darkening from there; further in, the background is the disk's median.
    LimbProfile prof(norm, l, std::max(12, int(0.05 * l.r)));
    if (!prof.usable()) return;
    std::vector<float> inside;
    for (int y = 0; y < img.h; y += 4)
        for (int x = 0; x < img.w; x += 4)
            if (prof.deep(x, y)) inside.push_back(norm.at(x, y));
    if (inside.empty()) return;
    const float mid = median(inside);
    const double scale = mid / prof.level[0];
    // Knee two standard deviations (from the MAD) below the background.
    for (float& v : inside) v = std::abs(v / mid - 1);
    const double knee = std::clamp(1 - 2 * 1.4826 * median(std::move(inside)), 0.5, 1.0);
    // Fade out over the 10 pixels before the profile has dropped 25%, short of
    // the steep edge: there 0.6 px of limb-fit error moves the ratio ~2%,
    // well inside the knee.
    double fade_end = -prof.in;
    while (fade_end < prof.out && prof.sky_like(fade_end + 1) < 0.25) ++fade_end;
    const double fade_start = fade_end - 10;
    for (int y = 0; y < img.h; ++y)
        for (int x = 0; x < img.w; ++x) {
            double d = prof.deep(x, y) ? -prof.in : prof.beyond(x, y);
            if (d >= fade_end) continue;
            double r = norm.at(x, y) / (scale * prof.at(d));
            if (!(r < knee) || !(r > 0)) continue;
            double t = std::clamp((fade_end - d) / (fade_end - fade_start), 0.0, 1.0);
            img.d[size_t(y) * img.w + x] *= float(std::pow(r / knee, strength * t * t * (3 - 2 * t)));
        }
}

/// Fraction of the disk's pixels at the top of the range (clipped).
static double saturated_fraction(const Img& img, const Limb& c, float clip) {
    size_t n = 0, sat = 0;
    double r2 = c.minor() * c.minor();
    for (int y = 0; y < img.h; ++y)
        for (int x = 0; x < img.w; ++x)
            if ((x - c.cx) * (x - c.cx) + (y - c.cy) * (y - c.cy) < r2) {
                ++n;
                sat += img.at(x, y) >= clip;
            }
    return n ? double(sat) / n : 0;
}

struct Frame {
    fs::path path;
    int w, h;
    Limb disk;
    double rms;
    size_t npts;
    float median;
    double rot = 0, rot_corr = 1;
    Illumination illum = {};
    double saturated = 0;
    Source src = {};
};

static std::vector<fs::path> collect_inputs(const std::vector<fs::path>& inputs) {
    std::vector<fs::path> files;
    if (inputs.size() == 1 && fs::is_directory(inputs[0])) {
        for (auto& e : fs::directory_iterator(inputs[0])) {
            if (e.is_regular_file() && format_of(e.path())) files.push_back(e.path());
        }
    } else {
        files = inputs;
    }
    std::sort(files.begin(), files.end());
    if (files.empty()) throw std::runtime_error("no PNG, TIFF or FITS images found");
    return files;
}

/// Largest crop (half sizes, centred on the disk) inside every frame once the
/// frame's rotation is applied.  Coordinates are kept one pixel clear of the
/// frame edge so bicubic samples never need clamped neighbours.
static std::pair<int, int> common_crop(const std::vector<Frame>& frames, bool unflatten) {
    double hw = INFINITY, hh = INFINITY;
    for (auto& f : frames) {
        hw = std::min({hw, f.disk.cx - 1, f.w - 2 - f.disk.cx});
        hh = std::min({hh, f.disk.cy - 1, f.h - 2 - f.disk.cy});
    }
    auto fits = [&](double m) {
        for (auto& f : frames) {
            Mapping map(f.disk, f.rot, unflatten);
            for (double x : {-hw * m, hw * m})
                for (double y : {-hh * m, hh * m}) {
                    double sx, sy;
                    map.to_source(x, y, sx, sy);
                    if (sx < 1 || sy < 1 || sx > f.w - 2 || sy > f.h - 2) return false;
                }
        }
        return true;
    };
    double lo = 0, hi = 1;
    if (fits(1)) {
        lo = 1;
    } else {
        for (int i = 0; i < 40; ++i) {
            double m = 0.5 * (lo + hi);
            (fits(m) ? lo : hi) = m;
        }
    }
    hw = std::floor(hw * lo);
    hh = std::floor(hh * lo);
    if (hw < 1 || hh < 1) throw std::runtime_error("the frames have no common area");
    return {int(hw), int(hh)};
}

/// Area-average resize (nearest neighbour when enlarging).
static std::vector<float> resize(const std::vector<float>& d, int w, int h, int nw, int nh) {
    auto span = [](int o, int n, int nn) {
        int a = int(int64_t(o) * n / nn);
        int b = std::max(a + 1, int((int64_t(o + 1) * n + nn - 1) / nn));
        return std::pair{a, std::min(n, b)};
    };
    std::vector<float> out(size_t(nw) * nh);
    for (int oy = 0; oy < nh; ++oy) {
        auto [ya, yb] = span(oy, h, nh);
        for (int ox = 0; ox < nw; ++ox) {
            auto [xa, xb] = span(ox, w, nw);
            float total = 0;
            for (int y = ya; y < yb; ++y)
                for (int x = xa; x < xb; ++x) total += d[size_t(y) * w + x];
            out[size_t(oy) * nw + ox] = total / float((xb - xa) * (yb - ya));
        }
    }
    return out;
}

/// GIF LZW compression of 8-bit pixels (root code size 8), following the
/// code-size and table-reset rules of the common gif.h encoder.  The string
/// table is indexed by (prefix code, next byte); entries are tagged with a
/// generation number so a table reset doesn't have to clear it.
static std::vector<uint8_t> lzw8(const std::vector<uint8_t>& px) {
    constexpr int CLEAR = 256;
    std::vector<uint16_t> dict(4096 * 256);
    std::vector<uint32_t> gens(4096 * 256, 0);
    std::vector<uint8_t> out;
    out.reserve(px.size() + 1024);
    uint64_t acc = 0;
    int nb = 0;
    auto emit = [&](int code, int size) {
        acc |= uint64_t(code) << nb;
        nb += size;
        while (nb >= 8) {
            out.push_back(uint8_t(acc));
            acc >>= 8;
            nb -= 8;
        }
    };
    int size = 9, maxc = CLEAR + 1, cur = px[0];
    uint32_t g = 1;
    emit(CLEAR, 9);
    for (size_t i = 1; i < px.size(); ++i) {
        int c = px[i];
        size_t key = size_t(cur) * 256 + c;
        if (gens[key] == g) {
            cur = dict[key];
            continue;
        }
        emit(cur, size);
        ++maxc;
        dict[key] = uint16_t(maxc);
        gens[key] = g;
        if (maxc >= (1 << size)) ++size;
        if (maxc == 4095) {
            emit(CLEAR, size);
            size = 9;
            maxc = CLEAR + 1;
            ++g;
        }
        cur = c;
    }
    emit(cur, size);
    emit(CLEAR, size);
    emit(CLEAR + 1, 9);
    if (nb > 0) out.push_back(uint8_t(acc));
    return out;
}

/// Looping GIF89a with a global 256-level gray palette, from frames already
/// LZW-encoded with a root code size of 8.
static void write_gif(const fs::path& p, int w, int h, int delay, const std::vector<std::vector<uint8_t>>& frames) {
    std::ofstream f(p, std::ios::binary);
    if (!f) throw std::runtime_error(p.string() + ": cannot create");
    auto u8 = [&](int v) { f.put(char(v)); };
    auto u16 = [&](int v) {
        u8(v & 0xFF);
        u8((v >> 8) & 0xFF);
    };
    f << "GIF89a";
    u16(w);
    u16(h);
    u8(0xF7);  // global table, 8-bit colour, 256 entries
    u8(0);
    u8(0);
    for (int v = 0; v < 256; ++v) {
        u8(v);
        u8(v);
        u8(v);
    }
    u8(0x21);
    u8(0xFF);
    u8(11);
    f << "NETSCAPE2.0";
    u8(3);
    u8(1);
    u16(0);  // loop forever
    u8(0);
    for (auto& lzw : frames) {
        u8(0x21);
        u8(0xF9);
        u8(4);
        u8(0);
        u16(delay);
        u8(0);
        u8(0);
        u8(0x2C);
        u16(0);
        u16(0);
        u16(w);
        u16(h);
        u8(0);
        u8(8);
        for (size_t i = 0; i < lzw.size(); i += 255) {
            size_t len = std::min<size_t>(255, lzw.size() - i);
            u8(int(len));
            f.write(reinterpret_cast<const char*>(lzw.data() + i), std::streamsize(len));
        }
        u8(0);
    }
    u8(0x3B);
    if (!f) throw std::runtime_error(p.string() + ": write failed");
}

/// Run f(0..n-1) on a pool of worker threads; the first exception thrown by
/// any call is rethrown here once the workers have stopped.
template <class F>
static void parallel_for(size_t n, F&& f) {
    std::atomic<size_t> next{0};
    std::exception_ptr err;
    std::mutex m;
    std::vector<std::thread> pool;
    unsigned workers = std::max(1u, std::thread::hardware_concurrency());
    for (size_t t = 0; t < std::min<size_t>(workers, n); ++t)
        pool.emplace_back([&] {
            for (size_t k; (k = next++) < n;) {
                try {
                    f(k);
                } catch (...) {
                    std::lock_guard lock(m);
                    if (!err) err = std::current_exception();
                    next = n;
                }
            }
        });
    for (auto& t : pool) t.join();
    if (err) std::rethrow_exception(err);
}

static int run(const Options& o) {
    auto files = collect_inputs(o.inputs);
    fs::path in_dir = files[0].parent_path();
    fs::path out_dir = o.out.is_absolute() ? o.out : in_dir / o.out;
    fs::create_directories(out_dir);
    const int nframes = int(files.size());
    const int reference = o.reference.value_or(nframes / 2);
    if (reference < 0 || reference >= nframes)
        throw std::runtime_error("--reference " + std::to_string(reference) + " is out of range (there are " +
                                 std::to_string(nframes) + " frames)");

    // Pass 1: disk geometry, brightness, polar profile and (with --flatten)
    // illumination model of every frame.
    std::fprintf(stderr, "measuring %d frames...\n", nframes);
    std::vector<Frame> frames(nframes);
    std::vector<std::vector<float>> profiles(nframes);
    parallel_for(files.size(), [&](size_t i) {
        Loaded l = load(files[i]);
        Img s = l.img.smoothed(2);
        LimbFit fit;
        try {
            fit = find_disk(s);
        } catch (const std::exception& e) {
            throw std::runtime_error(files[i].string() + ": " + e.what());
        }
        if (!o.no_rotate) profiles[i] = polar_profile(s, Mapping(fit.l, 0, !o.no_refraction), fit.l.major());
        frames[i] = Frame{files[i], l.img.w, l.img.h, fit.l, fit.rms, fit.npts, disk_median(l.img, fit.l)};
        frames[i].saturated = saturated_fraction(l.img, fit.l, l.src.clip);
        frames[i].src = std::move(l.src);
        // --disk-stretch needs the illumination model even without --flatten.
        if (o.flatten_degree > 0 || o.disk_stretch > 0)
            frames[i].illum = fit_illumination(l.img, fit.l, o.flatten_degree > 0 ? o.flatten_degree : 6);
    });

    // Field rotation relative to the reference frame.
    if (!o.no_rotate)
        parallel_for(frames.size(), [&](size_t i) {
            std::tie(frames[i].rot, frames[i].rot_corr) = measure_rotation(profiles[reference], profiles[i]);
        });

    // Report and log.  The minor axis angle is given as displayed: degrees
    // counter-clockwise from the image's +x axis.
    auto minor_deg = [](const Limb& l) { return std::fmod(180 - l.minor_angle() * 180 / pi, 180.0); };
    std::vector<double> radii;
    size_t name_w = 4;
    for (auto& f : frames) {
        radii.push_back(f.disk.major());
        name_w = std::max(name_w, f.path.filename().string().size());
    }
    double med_r = median(radii);
    std::printf("%-4s %-*s %10s %9s %9s %8s %6s %7s %6s %5s %8s %6s%s\n", "#", int(name_w), "file", "size", "cx", "cy",
                "radius", "flat%", "minor°", "rms", "pts", "rot°", "corr", o.flatten_degree ? "   illum%" : "");
    for (int i = 0; i < nframes; ++i) {
        auto& f = frames[i];
        std::string size = std::to_string(f.w) + "x" + std::to_string(f.h);
        std::printf("%-4d %-*s %10s %9.2f %9.2f %8.2f %6.3f %7.1f %6.2f %5zu %8.3f %6.3f", i, int(name_w),
                    f.path.filename().string().c_str(), size.c_str(), f.disk.cx, f.disk.cy, f.disk.major(),
                    100 * f.disk.flattening(), minor_deg(f.disk), f.rms, f.npts, f.rot * 180 / pi, f.rot_corr);
        // Range of the brightness model relative to its median, e.g. -12/+8.
        if (o.flatten_degree) {
            char range[32];
            std::snprintf(range, sizeof range, "%+.0f/%+.0f", 100 * (f.illum.lo - 1), 100 * (f.illum.hi - 1));
            std::printf(" %8s", range);
        }
        std::printf("\n");
        if (f.saturated > 0.001)
            std::fprintf(stderr, "warning: frame %d has %.1f%% of the disk clipped at full scale%s\n", i,
                         100 * f.saturated, o.flatten_degree ? "; --flatten can't restore detail there" : "");
        if (std::abs(f.disk.major() - med_r) > 0.01 * med_r)
            std::fprintf(stderr, "warning: frame %d radius %.1f differs from the median %.1f; check its limb fit\n", i,
                         f.disk.major(), med_r);
    }
    {
        fs::path log_path = out_dir / "heliostat.csv";
        std::ofstream log(log_path);
        log << "frame,file,width,height,cx,cy,major_radius,minor_radius,flattening_pct,minor_axis_deg,"
               "limb_rms,limb_points,rotation_deg,rotation_corr,illum_min_pct,illum_max_pct\n";
        char line[512];
        for (int i = 0; i < nframes; ++i) {
            auto& f = frames[i];
            std::snprintf(line, sizeof line, "%d,%s,%d,%d,%.3f,%.3f,%.3f,%.3f,%.4f,%.2f,%.3f,%zu,%.4f,%.4f,", i,
                          f.path.filename().string().c_str(), f.w, f.h, f.disk.cx, f.disk.cy, f.disk.major(),
                          f.disk.minor(), 100 * f.disk.flattening(), minor_deg(f.disk), f.rms, f.npts,
                          f.rot * 180 / pi, f.rot_corr);
            log << line;
            if (o.flatten_degree) {
                std::snprintf(line, sizeof line, "%.2f,%.2f", 100 * (f.illum.lo - 1), 100 * (f.illum.hi - 1));
                log << line;
            } else {
                log << ",";
            }
            log << "\n";
        }
        if (!log) throw std::runtime_error(log_path.string() + ": write failed");
    }

    // Deep inputs lose precision in PNG output; point out --native.
    if (!o.native) {
        auto deep = std::find_if(frames.begin(), frames.end(), [](const Frame& f) { return f.src.deep(); });
        if (deep != frames.end())
            std::fprintf(stderr,
                         "note: %s has %s samples, but aligned frames are written as 16-bit PNG;\n"
                         "      --native writes them in each input's own format and depth instead\n",
                         deep->path.filename().string().c_str(), deep->src.describe());
    }

    auto [hw, hh] = common_crop(frames, !o.no_refraction);
    const int ow = 2 * hw + 1, oh = 2 * hh + 1;
    std::printf("common area: %dx%d, disk centre at (%d, %d)\n", ow, oh, hw, hh);
    std::fflush(stdout);

    // Pass 2: resample, write aligned frames, and LZW-compress each GIF frame
    // (in the workers, as that is the slow part of GIF encoding).
    const float ref_median = frames[reference].median;
    const int gw = std::max(1, int(std::lround(ow * o.gif_scale)));
    const int gh = std::max(1, int(std::lround(oh * o.gif_scale)));
    if (gw > 65535 || gh > 65535)
        throw std::runtime_error("GIF would be " + std::to_string(gw) + "x" + std::to_string(gh) +
                                 ", beyond the format's limit");
    std::vector<std::vector<uint8_t>> gif_frames(nframes);
    parallel_for(frames.size(), [&](size_t i) {
        const Frame& f = frames[i];
        Loaded l = load(f.path);
        if (o.flatten_degree > 0)
            for (int y = 0; y < l.img.h; ++y)
                for (int x = 0; x < l.img.w; ++x) l.img.d[size_t(y) * l.img.w + x] /= float(f.illum.at(x, y));
        if (o.disk_stretch > 0) stretch_disk(l.img, f.disk, f.illum, o.flatten_degree > 0, o.disk_stretch);
        if (o.prominence_boost > 0) boost_prominences(l.img, f.disk, o.prominence_boost);
        Mapping map(f.disk, f.rot, !o.no_refraction);
        std::vector<float> out(size_t(ow) * oh);
        for (int oy = 0; oy < oh; ++oy) {
            for (int ox = 0; ox < ow; ++ox) {
                double sx, sy;
                map.to_source(ox - hw, oy - hh, sx, sy);
                out[size_t(oy) * ow + ox] = l.img.bicubic(sx, sy);
            }
        }
        save_aligned(out_dir, f.path, ow, oh, out, l.src, o.native);
        for (float& v : out) v = std::clamp(v, 0.0f, 65535.0f);

        float gain = o.no_normalize ? 1.0f : ref_median / std::max(1.0f, f.median);
        std::vector<float> scaled = (gw == ow && gh == oh) ? std::move(out) : resize(out, ow, oh, gw, gh);
        std::vector<uint8_t> g8(scaled.size());
        for (size_t k = 0; k < scaled.size(); ++k)
            g8[k] = uint8_t(std::clamp(std::round(scaled[k] * gain / 257.0f), 0.0f, 255.0f));
        gif_frames[i] = lzw8(g8);
    });

    if (nframes == 1) {
        std::printf("wrote 1 aligned frame (no GIF for a single frame) to %s\n", out_dir.string().c_str());
        return 0;
    }
    fs::path gif_path = out_dir / o.gif;
    write_gif(gif_path, gw, gh, (o.delay + 5) / 10, gif_frames);
    std::printf("wrote %d aligned frames and %s\n", nframes, gif_path.string().c_str());
    return 0;
}

int main(int argc, char** argv) {
    try {
        return run(parse_args(argc, argv));
    } catch (const std::exception& e) {
        std::fprintf(stderr, "heliostat: %s\n", e.what());
        return 1;
    }
}
