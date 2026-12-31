// Turn nighttime lights GeoTIFFs into a timelapse video with smooth transitions.
//
// GDAL crops every file onto one shared pixel grid. Brightness is put on a log
// scale that stays the same for the whole video, so a brighter pixel always
// means more light. Transitions blend that brightness, not the coloured
// pictures. Frames are piped to ffmpeg, which writes H.264.

#include <gdal_priv.h>
#include <gdal_utils.h>

#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <regex>
#include <stdexcept>
#include <string>
#include <vector>

extern char** environ;
namespace fs = std::filesystem;

namespace {

[[noreturn]] void fail(const std::string& message) { throw std::runtime_error(message); }

// --- Options -----------------------------------------------------------------

struct Options {
  std::array<double, 4> bbox{-180, -65, 180, 75};  // west south east north
  double vmax = 0;                                 // 0 = choose from the last file
  double hold = 0.6, fade = 0.8;                   // seconds
  int fps = 30;
  int size = 1280;  // longest side in pixels
  bool monthly = false;
  std::string out = "timelapse.mp4";
  std::string diff;
  std::string font;  // family name or font file, empty = default
  std::vector<std::string> inputs;
};

const char* const kUsage = R"(Usage: ntl_timelapse [options] INPUT...

INPUT is a GeoTIFF, a monthly YYYY.zip, or a folder of downloaded files.
Files are put in date order using the YYYY or YYYYMM in their names.
Videos and maps are saved in the "output" folder unless you give a path.

  --bbox W S E N   area to show, in degrees (default: the whole dataset)
  --out FILE.mp4   video to write (default: timelapse.mp4)
  --diff FILE.png  also save a map of the change from first to last
  --vmax N         brightness shown as full white-yellow, in nW/cm2/sr
                   (default: chosen from the last file)
  --hold SECONDS   how long each date stays on screen (default: 0.6)
  --fade SECONDS   length of each transition, 0 for hard cuts (default: 0.8)
  --fps N          frames per second (default: 30)
  --size N         longest side of the video in pixels (default: 1280)
  --font NAME      font family or font file for the text
  --monthly        for a folder, use the monthly files, not the annual ones
  -h, --help       show this help
)";

double toNumber(const std::string& text, const std::string& option) {
  char* end = nullptr;
  const double value = std::strtod(text.c_str(), &end);
  if (text.empty() || *end != '\0' || !std::isfinite(value))
    fail(option + ": not a number: " + text);
  return value;
}

int toInt(const std::string& text, const std::string& option, int low, int high) {
  const double value = toNumber(text, option);
  if (value != std::floor(value) || value < low || value > high)
    fail(option + " must be a whole number from " + std::to_string(low) + " to " +
         std::to_string(high));
  return static_cast<int>(value);
}

// A plain file name goes in the output folder; a path is used as given.
std::string outputPath(const std::string& name) {
  const fs::path path(name);
  return path.has_parent_path() ? name : (fs::path("output") / path).string();
}

Options parseOptions(int argc, char** argv) {
  Options o;
  int i = 1;
  auto next = [&](const std::string& option) -> std::string {
    if (++i >= argc) fail(option + " needs a value");
    return argv[i];
  };
  for (; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--bbox") {
      for (double& v : o.bbox) v = toNumber(next(a), a);
    } else if (a == "--out") {
      o.out = next(a);
    } else if (a == "--diff") {
      o.diff = next(a);
    } else if (a == "--vmax") {
      o.vmax = toNumber(next(a), a);
      if (o.vmax <= 0) fail("--vmax must be above 0");
    } else if (a == "--hold") {
      o.hold = toNumber(next(a), a);
    } else if (a == "--fade") {
      o.fade = toNumber(next(a), a);
    } else if (a == "--fps") {
      o.fps = toInt(next(a), a, 1, 120);
    } else if (a == "--size") {
      o.size = toInt(next(a), a, 160, 7680);
    } else if (a == "--font") {
      o.font = next(a);
    } else if (a == "--monthly") {
      o.monthly = true;
    } else if (a == "-h" || a == "--help") {
      std::cout << kUsage;
      std::exit(0);
    } else if (a.size() > 1 && a[0] == '-') {
      fail("unknown option: " + a);
    } else {
      o.inputs.push_back(a);
    }
  }
  if (o.inputs.empty()) fail("no input files (see --help)");
  if (o.hold < 0 || o.fade < 0 || o.hold > 60 || o.fade > 60)
    fail("--hold and --fade must be from 0 to 60 seconds");
  const auto [w, s, e, n] = o.bbox;
  if (w >= e || s >= n || w < -180 || e > 180 || s < -90 || n > 90)
    fail("--bbox must be WEST SOUTH EAST NORTH in degrees");
  if (fs::path(o.out).extension() != ".mp4") fail("--out must end in .mp4");
  if (!o.diff.empty() && fs::path(o.diff).extension() != ".png") fail("--diff must end in .png");
  o.out = outputPath(o.out);
  if (!o.diff.empty()) o.diff = outputPath(o.diff);
  return o;
}

// --- Input files -------------------------------------------------------------

struct Input {
  std::string path;
  int year = 0;
  int month = 0;  // 0 for an annual composite

  int key() const { return year * 100 + month; }
  std::string label() const {
    char text[16];
    if (month)
      std::snprintf(text, sizeof text, "%04d-%02d", year, month);
    else
      std::snprintf(text, sizeof text, "%04d", year);
    return text;
  }
  // The date as shown in the video.
  std::string title() const {
    static const char* const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    return (month ? months[month - 1] + std::string(" ") : "") + std::to_string(year);
  }
  // The years before 2012 were rebuilt from the older DMSP satellites.
  std::string source() const { return year < 2012 ? "Reconstructed from DMSP" : "VIIRS"; }
};

bool hasExtension(const std::string& path, const char* wanted) {
  std::string e = fs::path(path).extension().string();
  std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return std::tolower(c); });
  return e == wanted;
}

bool parseDate(const std::string& path, Input& input) {
  static const std::regex pattern(R"((?:^|[^0-9])((?:19|20)[0-9]{2})(0[1-9]|1[0-2])?\.tiff?$)",
                                  std::regex::icase);
  const std::string name = fs::path(path).filename().string();
  std::smatch m;
  if (!std::regex_search(name, m, pattern)) return false;
  input = {path, std::stoi(m[1]), m[2].matched ? std::stoi(m[2]) : 0};
  return true;
}

void addZip(const std::string& zip, std::vector<Input>& inputs) {
  const std::string root = "/vsizip/" + fs::absolute(zip).string();
  char** names = VSIReadDirRecursive(root.c_str());
  const size_t before = inputs.size();
  for (char** n = names; n && *n; ++n) {
    Input input;
    // Zips made on a Mac can contain "._name" files that are not images.
    if (fs::path(*n).filename().string().rfind("._", 0) != 0 &&
        parseDate(root + "/" + *n, input))
      inputs.push_back(input);
  }
  CSLDestroy(names);
  if (inputs.size() == before) fail("no dated GeoTIFFs inside " + zip);
}

std::vector<Input> collectInputs(const Options& o) {
  std::vector<Input> inputs;
  for (const std::string& path : o.inputs) {
    Input input;
    if (fs::is_directory(path)) {
      for (const auto& entry : fs::directory_iterator(path)) {
        const std::string file = entry.path().string();
        if (entry.path().filename().string().rfind("._", 0) == 0) continue;
        if (o.monthly && hasExtension(file, ".zip"))
          addZip(file, inputs);
        else if (parseDate(file, input) && (input.month != 0) == o.monthly)
          inputs.push_back(input);
      }
    } else if (hasExtension(path, ".zip")) {
      addZip(path, inputs);
    } else if (parseDate(path, input)) {
      inputs.push_back(input);
    } else {
      fail("no YYYY or YYYYMM date in the file name: " + path);
    }
  }
  if (inputs.empty()) fail("no matching GeoTIFFs found");
  std::sort(inputs.begin(), inputs.end(),
            [](const Input& a, const Input& b) { return a.key() < b.key(); });
  for (size_t i = 1; i < inputs.size(); ++i)
    if (inputs[i].key() == inputs[i - 1].key())
      fail("two files for " + inputs[i].label() + ": " + inputs[i - 1].path + " and " +
           inputs[i].path);
  return inputs;
}

// --- Reading rasters ---------------------------------------------------------

struct Grid {
  std::array<double, 4> bbox;
  int width, height;
};

// Degrees of longitude shrink away from the equator, so the picture is
// narrowed by cos(latitude) to keep places in their true shape.
Grid makeGrid(const Options& o) {
  const auto [w, s, e, n] = o.bbox;
  const double aspect = (e - w) * std::cos((s + n) / 2 * M_PI / 180) / (n - s);
  double width = o.size, height = o.size;
  (aspect >= 1 ? height : width) = aspect >= 1 ? o.size / aspect : o.size * aspect;
  auto even = [](double v) { return std::max(2, 2 * static_cast<int>(std::lround(v / 2))); };
  return {o.bbox, even(width), even(height)};
}

using Pixels = std::vector<float>;
using Dataset = std::unique_ptr<GDALDataset, decltype(&GDALClose)>;

Pixels readRadiance(const Input& input, const Grid& g) {
  Dataset source(GDALDataset::Open(input.path.c_str(), GDAL_OF_RASTER | GDAL_OF_VERBOSE_ERROR),
                 GDALClose);
  if (!source) fail("cannot open " + input.path);
  double transform[6];
  if (source->GetGeoTransform(transform) != CE_None) fail("no map position in " + input.path);

  // Average when shrinking so small towns still count; interpolate when enlarging.
  const double step = (g.bbox[2] - g.bbox[0]) / g.width;
  const char* method = step > 1.5 * std::abs(transform[1]) ? "average" : "bilinear";

  CPLStringList args;
  auto add = [&](std::initializer_list<std::string> list) {
    for (const std::string& s : list) args.AddString(s.c_str());
  };
  add({"-of", "MEM", "-ot", "Float32", "-t_srs", "EPSG:4326", "-dstnodata", "-9999", "-r", method});
  add({"-te", CPLSPrintf("%.12f", g.bbox[0]), CPLSPrintf("%.12f", g.bbox[1]),
       CPLSPrintf("%.12f", g.bbox[2]), CPLSPrintf("%.12f", g.bbox[3])});
  add({"-ts", std::to_string(g.width), std::to_string(g.height)});
  // Full detail is read on purpose: overviews may have been made without averaging.
  add({"-ovr", "NONE", "-multi", "-wo", "NUM_THREADS=ALL_CPUS", "-wm", "512"});

  std::unique_ptr<GDALWarpAppOptions, decltype(&GDALWarpAppOptionsFree)> options(
      GDALWarpAppOptionsNew(args.List(), nullptr), GDALWarpAppOptionsFree);
  if (!options) fail("bad warp options");
  GDALDatasetH handle = GDALDataset::ToHandle(source.get());
  int usageError = 0;
  CPLErrorReset();
  Dataset warped(GDALDataset::FromHandle(
                     GDALWarp("", nullptr, 1, &handle, options.get(), &usageError)),
                 GDALClose);
  if (!warped || CPLGetLastErrorType() >= CE_Failure) fail("cannot read " + input.path);

  Pixels pixels(static_cast<size_t>(g.width) * g.height);
  if (warped->GetRasterBand(1)->RasterIO(GF_Read, 0, 0, g.width, g.height, pixels.data(), g.width,
                                         g.height, GDT_Float32, 0, 0) != CE_None)
    fail("cannot read " + input.path);
  for (float& v : pixels)
    if (!(v > 0) || !std::isfinite(v)) v = 0;  // includes missing data (-9999)
  return pixels;
}

float percentile(Pixels values, double fraction) {
  const auto at = values.begin() + static_cast<long>(fraction * (values.size() - 1));
  std::nth_element(values.begin(), at, values.end());
  return *at;
}

// Radiance -> 0..1 on the shared log scale. Light above vmax goes past 1: the
// palette caps the colour, while the change map still sees the difference.
void toBrightness(Pixels& pixels, double vmax) {
  const float scale = static_cast<float>(1 / std::log1p(vmax));
  for (float& v : pixels) v = std::log1p(v) * scale;
}

// --- Drawing -----------------------------------------------------------------

using Colour = std::array<uint8_t, 3>;

class Palette {
 public:
  explicit Palette(const std::vector<uint32_t>& stops) : table_(1024) {
    for (size_t i = 0; i < table_.size(); ++i) {
      const double at = static_cast<double>(i) / (table_.size() - 1) * (stops.size() - 1);
      const size_t low = std::min(static_cast<size_t>(at), stops.size() - 2);
      for (int c = 0; c < 3; ++c) {
        const int shift = 16 - 8 * c;
        const double a = (stops[low] >> shift) & 255, b = (stops[low + 1] >> shift) & 255;
        table_[i][c] = static_cast<uint8_t>(std::lround(a + (b - a) * (at - low)));
      }
    }
  }
  const Colour& operator()(float t) const {
    const float limited = std::min(1.0f, std::max(0.0f, t));
    return table_[static_cast<size_t>(limited * (table_.size() - 1) + 0.5f)];
  }

 private:
  std::vector<Colour> table_;
};

// matplotlib's "inferno", sampled every 10%.
const Palette kInferno({0x000004, 0x160b39, 0x420a68, 0x6a176e, 0x932667, 0xbc3754, 0xdd513a,
                        0xf37819, 0xfca50a, 0xf6d746, 0xfcffa4});
// Blue = dimmer, black = no change, red to yellow = brighter.
const Palette kChange({0x9be7ff, 0x2f8fe8, 0x123a7a, 0x000000, 0x8a1c10, 0xf0641e, 0xffe680});

struct Image {
  int width, height;
  std::vector<uint8_t> rgb;

  Image(int w, int h) : width(w), height(h), rgb(static_cast<size_t>(w) * h * 3) {}

  void set(int x, int y, const Colour& c) {
    if (x < 0 || y < 0 || x >= width || y >= height) return;
    std::copy(c.begin(), c.end(), rgb.begin() + (static_cast<size_t>(y) * width + x) * 3);
  }
  void fill(int x, int y, int w, int h, const Colour& c) {
    for (int j = 0; j < h; ++j)
      for (int i = 0; i < w; ++i) set(x + i, y + j, c);
  }
  // Mixes a grey level over what is already there; alpha runs from 0 to 1.
  void blend(int x, int y, float grey, float alpha) {
    if (x < 0 || y < 0 || x >= width || y >= height) return;
    uint8_t* pixel = &rgb[(static_cast<size_t>(y) * width + x) * 3];
    for (int c = 0; c < 3; ++c)
      pixel[c] = static_cast<uint8_t>(std::lround(pixel[c] + (grey - pixel[c]) * alpha));
  }
};

std::vector<uint32_t> decodeUtf8(const std::string& text) {
  std::vector<uint32_t> codes;
  for (const char ch : text) {
    const auto byte = static_cast<uint8_t>(ch);
    if ((byte & 0xC0) == 0x80 && !codes.empty())
      codes.back() = codes.back() << 6 | (byte & 0x3F);
    else
      codes.push_back(byte < 0x80 ? byte : byte < 0xE0 ? byte & 0x1F : byte & 0x0F);
  }
  return codes;
}

// One font file at any size, drawn with FreeType.
class Font {
 public:
  // name is a family or a font file; empty picks a clean sans-serif font.
  Font(const std::string& name, int weight) {
    std::string file = name;
    int index = 0;
    if (name.empty() || !fs::is_regular_file(name)) file = find(name, weight, index);
    if (FT_Init_FreeType(&library_) != 0) fail("cannot start FreeType");
    if (FT_New_Face(library_, file.c_str(), index, &face_) != 0) {
      FT_Done_FreeType(library_);
      fail("cannot use font file " + file);
    }
  }
  ~Font() {
    FT_Done_Face(face_);
    FT_Done_FreeType(library_);
  }
  Font(const Font&) = delete;
  Font& operator=(const Font&) = delete;

  int width(const std::string& text, int size) const {
    int pen = 0;
    layout(text, size, [&](int, FT_GlyphSlot) {}, pen);
    return pen;
  }

  int capHeight(int size) const {
    int pen = 0, height = 0;
    layout("H", size, [&](int, FT_GlyphSlot g) { height = g->bitmap_top; }, pen);
    return height;
  }

  // White text on a soft shadow, so it stays readable over bright areas.
  void draw(Image& image, int x, int baseline, const std::string& text, int size) const {
    const int radius = std::max(1, size / 10), pad = 4 * radius;
    const int w = width(text, size) + 2 * pad + size, h = 2 * size + 2 * pad;
    const int left = x - pad, top = baseline - pad - size - size / 4;

    std::vector<float> mask(static_cast<size_t>(w) * h);
    int pen = 0;
    layout(text, size, [&](int at, FT_GlyphSlot g) {
      for (unsigned row = 0; row < g->bitmap.rows; ++row)
        for (unsigned col = 0; col < g->bitmap.width; ++col) {
          const int px = at + g->bitmap_left + static_cast<int>(col) + pad;
          const int py = baseline - g->bitmap_top + static_cast<int>(row) - top;
          if (px < 0 || py < 0 || px >= w || py >= h) continue;
          float& m = mask[static_cast<size_t>(py) * w + px];
          m = std::max(m, g->bitmap.buffer[static_cast<int>(row) * g->bitmap.pitch +
                                           static_cast<int>(col)] / 255.0f);
        }
    }, pen);

    std::vector<float> shadow = mask;
    for (int pass = 0; pass < 2; ++pass) {
      blur(shadow, w, h, radius, 1, w);
      blur(shadow, h, w, radius, w, 1);
    }
    for (int j = 0; j < h; ++j)
      for (int i = 0; i < w; ++i) {
        const size_t at = static_cast<size_t>(j) * w + i;
        const float dark = std::min(1.0f, 2.5f * shadow[at]) * 0.8f;
        if (dark > 0) image.blend(left + i, top + j, 0, dark);
        if (mask[at] > 0) image.blend(left + i, top + j, 255, mask[at]);
      }
  }

 private:
  static std::string find(const std::string& name, int weight, int& index) {
    FcPattern* pattern = FcPatternCreate();
    auto family = [&](const char* f) {
      FcPatternAddString(pattern, FC_FAMILY, reinterpret_cast<const FcChar8*>(f));
    };
    if (!name.empty()) family(name.c_str());
    for (const char* f : {"Avenir Next", "Inter", "Helvetica Neue", "Noto Sans", "DejaVu Sans",
                          "sans-serif"})
      family(f);
    FcPatternAddInteger(pattern, FC_WEIGHT, weight);
    FcPatternAddBool(pattern, FC_SCALABLE, FcTrue);
    FcConfigSubstitute(nullptr, pattern, FcMatchPattern);
    FcDefaultSubstitute(pattern);
    FcResult result;
    FcPattern* match = FcFontMatch(nullptr, pattern, &result);

    std::string file;
    bool sameFamily = name.empty();
    FcChar8* text = nullptr;
    if (match && FcPatternGetString(match, FC_FILE, 0, &text) == FcResultMatch) {
      file = reinterpret_cast<const char*>(text);
      FcPatternGetInteger(match, FC_INDEX, 0, &index);
      for (int i = 0; FcPatternGetString(match, FC_FAMILY, i, &text) == FcResultMatch; ++i)
        if (FcStrCmpIgnoreCase(text, reinterpret_cast<const FcChar8*>(name.c_str())) == 0)
          sameFamily = true;
    }
    if (match) FcPatternDestroy(match);
    FcPatternDestroy(pattern);
    if (file.empty()) fail("no usable font found, pass one with --font");
    if (!sameFamily) fail("font not found: " + name);
    return file;
  }

  // Calls use(x, glyph) for each letter; pen ends at the width of the text.
  template <typename Use>
  void layout(const std::string& text, int size, Use use, int& pen) const {
    FT_Set_Pixel_Sizes(face_, 0, static_cast<FT_UInt>(size));
    FT_Pos at = 0;  // 1/64 pixel
    FT_UInt previous = 0;
    for (const uint32_t code : decodeUtf8(text)) {
      const FT_UInt index = FT_Get_Char_Index(face_, code);
      FT_Vector kern{0, 0};
      if (previous && index) FT_Get_Kerning(face_, previous, index, FT_KERNING_DEFAULT, &kern);
      at += kern.x;
      if (FT_Load_Glyph(face_, index, FT_LOAD_RENDER | FT_LOAD_NO_BITMAP | FT_LOAD_NO_HINTING) == 0) {
        use(static_cast<int>((at + 32) >> 6), face_->glyph);
        at += face_->glyph->advance.x;
      }
      previous = index;
    }
    pen = static_cast<int>((at + 63) >> 6);
  }

  // Box blur along lines of n values, step apart; there are `lines` of them.
  static void blur(std::vector<float>& v, int n, int lines, int radius, int step, int lineStep) {
    std::vector<float> line(n);
    for (int l = 0; l < lines; ++l) {
      float* start = v.data() + static_cast<size_t>(l) * lineStep;
      for (int i = 0; i < n; ++i) line[i] = start[static_cast<size_t>(i) * step];
      float sum = 0;
      for (int i = -radius; i < n; ++i) {
        if (i + radius < n) sum += line[i + radius];
        if (i - radius - 1 >= 0) sum -= line[i - radius - 1];
        if (i >= 0) start[static_cast<size_t>(i) * step] = std::max(0.0f, sum) / (2 * radius + 1);
      }
    }
  }

  FT_Library library_ = nullptr;
  FT_Face face_ = nullptr;
};

struct Fonts {
  Font title, text;
  explicit Fonts(const std::string& name)
      : title(name, FC_WEIGHT_DEMIBOLD), text(name, FC_WEIGHT_MEDIUM) {}
};

// Title at the top left, colour scale at the bottom left.
void drawLegend(Image& image, const Fonts& fonts, const std::string& title,
                const std::string& note, const Palette& palette, const std::string& low,
                const std::string& high, const std::string& unit) {
  const int side = std::min(image.width, image.height);
  const int margin = std::max(6, side / 28), room = image.width - 2 * margin;
  auto fit = [&](const Font& font, const std::string& text, int size) {
    while (size > 6 && font.width(text, size) > room) --size;
    return size;
  };
  const int titleSize = fit(fonts.title, title, std::max(20, side / 11));
  const int noteSize = fit(fonts.text, note, std::max(11, side / 38));
  const int small = std::max(11, side / 42);

  int y = margin + fonts.title.capHeight(titleSize);
  fonts.title.draw(image, margin, y, title, titleSize);
  y += noteSize + fonts.text.capHeight(noteSize);
  fonts.text.draw(image, margin, y, note, noteSize);

  const int needed = fonts.text.width(low, small) + fonts.text.width(high, small) + 2 * small;
  const int barWidth = std::min(room, std::max(side / 3, needed));
  const int barHeight = std::max(4, side / 90);
  const int labels = image.height - margin;
  const int barY = labels - fonts.text.capHeight(small) - small * 2 / 3 - barHeight;
  const int line = std::max(1, side / 900);
  image.fill(margin - line, barY - line, barWidth + 2 * line, barHeight + 2 * line,
             {150, 150, 150});
  for (int i = 0; i < barWidth; ++i)
    image.fill(margin + i, barY, 1, barHeight, palette(static_cast<float>(i) / (barWidth - 1)));
  fonts.text.draw(image, margin, labels, low, small);
  fonts.text.draw(image, margin + barWidth - fonts.text.width(high, small), labels, high, small);
  fonts.text.draw(image, margin, barY - small * 2 / 3, unit, small);
}

std::string shortNumber(double v) {
  char text[32];
  std::snprintf(text, sizeof text, v < 10 ? "%.1f" : "%.0f", v);
  return text;
}

// --- Video output ------------------------------------------------------------

// Runs ffmpeg and feeds it raw frames. The video is written under a temporary
// name and only takes its final name once it is complete.
class VideoWriter {
 public:
  VideoWriter(const std::string& path, int width, int height, int fps)
      : path_(path), partial_(path + ".partial") {
    int fd[2];
    if (pipe(fd) != 0) fail("cannot create a pipe");
    fcntl(fd[1], F_SETFD, FD_CLOEXEC);

    const std::string size = std::to_string(width) + "x" + std::to_string(height);
    // A leading "-" in a file name must not be taken for an ffmpeg option.
    const std::string target = "file:" + partial_;
    std::vector<std::string> args = {
        "ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
        "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", size, "-r", std::to_string(fps), "-i", "-",
        "-vf", "scale=out_color_matrix=bt709:out_range=tv", "-c:v", "libx264", "-crf", "18",
        "-preset", "medium", "-pix_fmt", "yuv420p", "-colorspace", "bt709", "-color_primaries",
        "bt709", "-color_trc", "bt709", "-movflags", "+faststart", "-f", "mp4", target};
    std::vector<char*> argv;
    for (std::string& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, fd[0], STDIN_FILENO);
    if (fd[0] != STDIN_FILENO) posix_spawn_file_actions_addclose(&actions, fd[0]);
    const int error = posix_spawnp(&pid_, "ffmpeg", &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    close(fd[0]);
    if (error != 0) {
      close(fd[1]);
      pid_ = -1;
      fail("cannot start ffmpeg (brew install ffmpeg)");
    }
    fd_ = fd[1];
  }

  VideoWriter(const VideoWriter&) = delete;
  VideoWriter& operator=(const VideoWriter&) = delete;

  ~VideoWriter() {
    if (pid_ < 0) return;
    stop();
    std::remove(partial_.c_str());
  }

  void write(const Image& image) {
    const uint8_t* data = image.rgb.data();
    size_t left = image.rgb.size();
    while (left > 0) {
      const ssize_t n = ::write(fd_, data, left);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) fail("ffmpeg stopped early, see its message above");
      data += n;
      left -= static_cast<size_t>(n);
    }
  }

  void finish() {
    if (!stop()) {
      std::remove(partial_.c_str());
      fail("ffmpeg failed, see its message above");
    }
    fs::rename(partial_, path_);
  }

 private:
  bool stop() {
    close(fd_);
    int status = 0;
    while (waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
    }
    pid_ = -1;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
  }

  std::string path_, partial_;
  pid_t pid_ = -1;
  int fd_ = -1;
};

void savePng(const Image& image, const std::string& path) {
  GDALDriver* memory = GetGDALDriverManager()->GetDriverByName("MEM");
  GDALDriver* png = GetGDALDriverManager()->GetDriverByName("PNG");
  if (!memory || !png) fail("this GDAL build cannot write PNG");
  Dataset canvas(memory->Create("", image.width, image.height, 3, GDT_Byte, nullptr), GDALClose);
  if (!canvas ||
      canvas->RasterIO(GF_Write, 0, 0, image.width, image.height,
                       const_cast<uint8_t*>(image.rgb.data()), image.width, image.height, GDT_Byte,
                       3, nullptr, 3, 3 * image.width, 1) != CE_None)
    fail("cannot prepare " + path);
  Dataset saved(png->CreateCopy(path.c_str(), canvas.get(), FALSE, nullptr, nullptr, nullptr),
                GDALClose);
  if (!saved) fail("cannot write " + path);
}

// --- Main steps --------------------------------------------------------------

void renderVideo(const Options& o, const Fonts& fonts, const std::vector<Input>& inputs,
                 const Grid& grid, double vmax, Pixels& first, Pixels& last) {
  VideoWriter video(o.out, grid.width, grid.height, o.fps);
  Image image(grid.width, grid.height);

  // Shows a blend of two dates. The label changes halfway through.
  auto show = [&](const Pixels& a, const Pixels& b, float t, const Input& labelled, int times) {
    for (size_t i = 0; i < a.size(); ++i) {
      const Colour& c = kInferno(a[i] + (b[i] - a[i]) * t);
      std::copy(c.begin(), c.end(), image.rgb.begin() + i * 3);
    }
    drawLegend(image, fonts, labelled.title(), labelled.source(), kInferno, "0",
               shortNumber(vmax) + "+", "nW/cm²/sr");
    for (int i = 0; i < times; ++i) video.write(image);
  };

  const int holdFrames = std::max(1, static_cast<int>(std::lround(o.hold * o.fps)));
  const int fadeFrames = static_cast<int>(std::lround(o.fade * o.fps));

  Pixels current;
  for (size_t i = 0; i < inputs.size(); ++i) {
    std::cerr << "[" << i + 1 << "/" << inputs.size() << "] " << inputs[i].label() << "\n";
    Pixels next = i + 1 == inputs.size() && !last.empty() ? last : readRadiance(inputs[i], grid);
    toBrightness(next, vmax);
    if (i == 0) {
      first = next;
    } else {
      for (int f = 1; f <= fadeFrames; ++f) {
        const float x = static_cast<float>(f) / (fadeFrames + 1);
        const float eased = x * x * (3 - 2 * x);  // start and end gently
        show(current, next, eased, inputs[x < 0.5f ? i - 1 : i], 1);
      }
    }
    current = std::move(next);
    show(current, current, 0, inputs[i], holdFrames);
  }
  video.finish();
  last = std::move(current);
}

void renderChange(const Options& o, const Fonts& fonts, const std::vector<Input>& inputs,
                  const Grid& grid, const Pixels& first, const Pixels& last) {
  Image image(grid.width, grid.height);
  for (size_t i = 0; i < first.size(); ++i) {
    const Colour& c = kChange(0.5f + 0.5f * (last[i] - first[i]));
    std::copy(c.begin(), c.end(), image.rgb.begin() + i * 3);
  }
  const Input &a = inputs.front(), &b = inputs.back();
  const std::string note =
      a.source() == b.source() ? a.source() : a.source() + ", then " + b.source();
  drawLegend(image, fonts, a.title() + " – " + b.title(), note, kChange, "Dimmer", "Brighter",
             "Change in light (log scale)");
  savePng(image, o.diff);
}

void run(const Options& o) {
  const std::vector<Input> inputs = collectInputs(o);
  if (!o.diff.empty() && inputs.size() < 2) fail("--diff needs at least two dates");
  const Grid grid = makeGrid(o);
  const Fonts fonts(o.font);

  for (const std::string& path : {o.out, o.diff})
    if (fs::path(path).parent_path() == "output") fs::create_directories("output");

  Pixels first, last;
  double vmax = o.vmax;
  if (vmax == 0) {
    last = readRadiance(inputs.back(), grid);
    vmax = std::max(1.0f, percentile(last, 0.995));
  }
  std::cerr << inputs.size() << " dates, " << inputs.front().label() << " to "
            << inputs.back().label() << ", " << grid.width << "x" << grid.height << ", vmax "
            << shortNumber(vmax) << "\n";

  renderVideo(o, fonts, inputs, grid, vmax, first, last);
  std::cerr << "wrote " << o.out << "\n";
  if (!o.diff.empty()) {
    renderChange(o, fonts, inputs, grid, first, last);
    std::cerr << "wrote " << o.diff << "\n";
  }
}

}  // namespace

int main(int argc, char** argv) {
  std::signal(SIGPIPE, SIG_IGN);  // report a dead ffmpeg as an error instead
  try {
    const Options options = parseOptions(argc, argv);
    GDALAllRegister();
    CPLSetConfigOption("GDAL_PAM_ENABLED", "NO");  // no .aux.xml files next to outputs
    run(options);
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    return 1;
  }
}
