#include "convert/ContentCheck.h"
#include "convert/ClipGore.h"

#include "core/Log.h"
#include "core/Util.h"

#include <Windows.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Ocr.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <optional>
#include <set>

namespace s2r {

namespace {

constexpr int kScanVersion = 4; // 4: text read at <= 1024 px plus tiles (2048 px images read as gibberish)
constexpr double kBloodThreshold = 0.35;

// ---------------------------------------------------------------------------------------------------------------
// Word lists
// ---------------------------------------------------------------------------------------------------------------
// exact: the whole word must match (a plural "s" is allowed); otherwise the keyword may appear inside a longer word.
struct Keyword {
    const wchar_t* word;
    const char* category;
    bool exact;
};

// Words looked for in readable text (OCR).
const Keyword kTextWords[] = {
    // tobacco
    {L"cigarette", "tobacco", false}, {L"cigar", "tobacco", false}, {L"tobacco", "tobacco", false}, {L"smoking", "tobacco", false},
    {L"nicotine", "tobacco", false}, {L"marlboro", "tobacco", false}, {L"winston", "tobacco", false}, {L"vape", "tobacco", true},
    {L"cigs", "tobacco", true}, {L"сигарет", "tobacco", false}, {L"табак", "tobacco", false}, {L"курени", "tobacco", false},
    {L"курить", "tobacco", false},
    // alcohol
    {L"beer", "alcohol", true}, {L"wine", "alcohol", true}, {L"vodka", "alcohol", false}, {L"whiskey", "alcohol", false},
    {L"chatka", "alcohol", false}, {L"спирт", "alcohol", false}, // Half-Life: Alyx vodka brand; "spirit"
    {L"whisky", "alcohol", false}, {L"liquor", "alcohol", false}, {L"alcohol", "alcohol", false}, {L"booze", "alcohol", false},
    {L"tequila", "alcohol", false}, {L"champagne", "alcohol", false}, {L"brandy", "alcohol", false}, {L"cognac", "alcohol", false},
    {L"bourbon", "alcohol", false}, {L"brewery", "alcohol", false}, {L"brewing", "alcohol", false}, {L"lager", "alcohol", true},
    {L"pub", "alcohol", true}, {L"saloon", "alcohol", false}, {L"tavern", "alcohol", false}, {L"cocktail", "alcohol", false},
    {L"martini", "alcohol", false}, {L"budweiser", "alcohol", false}, {L"heineken", "alcohol", false}, {L"guinness", "alcohol", false},
    {L"smirnoff", "alcohol", false}, {L"jagermeister", "alcohol", false}, {L"водка", "alcohol", false}, {L"пиво", "alcohol", false},
    {L"вино", "alcohol", true}, {L"алкогол", "alcohol", false}, {L"коньяк", "alcohol", false},
    // drugs
    {L"drug", "drugs", true}, {L"cocaine", "drugs", false}, {L"heroin", "drugs", false}, {L"weed", "drugs", true},
    {L"marijuana", "drugs", false}, {L"cannabis", "drugs", false}, {L"narcotic", "drugs", false}, {L"meth", "drugs", true},
    {L"ecstasy", "drugs", false}, {L"opium", "drugs", false}, {L"наркот", "drugs", false},
    // gambling
    {L"casino", "gambling", false}, {L"poker", "gambling", false}, {L"roulette", "gambling", false}, {L"blackjack", "gambling", false},
    {L"jackpot", "gambling", false},
    // sexual content / profanity / hate
    {L"porn", "nudity", false}, {L"nude", "nudity", true}, {L"naked", "nudity", false}, {L"sexy", "nudity", true}, {L"sex", "nudity", true},
    {L"xxx", "nudity", true}, {L"fuck", "profanity", false}, {L"shit", "profanity", true}, {L"bullshit", "profanity", false},
    {L"bitch", "profanity", false}, {L"cunt", "profanity", true}, {L"dick", "profanity", true}, {L"cock", "profanity", true},
    {L"pussy", "profanity", false}, {L"asshole", "profanity", false}, {L"bastard", "profanity", false}, {L"whore", "profanity", false},
    {L"slut", "profanity", true}, {L"nigger", "profanity", false}, {L"nigga", "profanity", false}, {L"faggot", "profanity", false},
    {L"retard", "profanity", false}, {L"hitler", "profanity", false}, {L"nazi", "profanity", true}, {L"kkk", "profanity", true},
    // off-platform links
    {L"discord", "link", false}, {L"instagram", "link", false}, {L"facebook", "link", false}, {L"twitter", "link", false},
    {L"youtube", "link", false}, {L"tiktok", "link", false}, {L"telegram", "link", false},
};

// Words looked for in texture / material paths.
const Keyword kNameWords[] = {
    // gore
    {L"blood", "gore", false}, {L"gore", "gore", true}, {L"gib", "gore", true}, {L"guts", "gore", true}, {L"flesh", "gore", false},
    {L"corpse", "gore", false}, {L"cadaver", "gore", false}, {L"viscera", "gore", false}, {L"intestin", "gore", false},
    {L"entrail", "gore", false}, {L"severed", "gore", false}, {L"dismember", "gore", false}, {L"carcass", "gore", false},
    {L"zombie", "gore", false}, {L"decapitat", "gore", false}, {L"mutilat", "gore", false}, {L"wound", "gore", true},
    // tobacco / alcohol / drugs / gambling / nudity
    {L"cigar", "tobacco", false}, {L"tobacco", "tobacco", false}, {L"ashtray", "tobacco", false}, {L"nicotin", "tobacco", false},
    {L"marlboro", "tobacco", false}, {L"smoking", "tobacco", false},
    {L"beer", "alcohol", true}, {L"wine", "alcohol", true}, {L"vodka", "alcohol", false}, {L"whiskey", "alcohol", false},
    {L"chatka", "alcohol", false}, {L"спирт", "alcohol", false}, // Half-Life: Alyx vodka brand; "spirit"
    {L"whisky", "alcohol", false}, {L"liquor", "alcohol", false}, {L"alcohol", "alcohol", false}, {L"booze", "alcohol", false},
    {L"tequila", "alcohol", false}, {L"champagne", "alcohol", false}, {L"brandy", "alcohol", false}, {L"cognac", "alcohol", false},
    {L"bourbon", "alcohol", false}, {L"brewery", "alcohol", false}, {L"saloon", "alcohol", false}, {L"tavern", "alcohol", false},
    {L"cocktail", "alcohol", false}, {L"martini", "alcohol", false}, {L"keg", "alcohol", true},
    // ("weed" is left out here: in file names it is nearly always a plant, e.g. props_foliage/foliage_weed_001)
    {L"drug", "drugs", true}, {L"cocaine", "drugs", false}, {L"heroin", "drugs", false},
    {L"marijuana", "drugs", false}, {L"cannabis", "drugs", false}, {L"narcotic", "drugs", false}, {L"meth", "drugs", true},
    {L"casino", "gambling", false}, {L"poker", "gambling", false}, {L"roulette", "gambling", false}, {L"slotmachine", "gambling", false},
    {L"nude", "nudity", true}, {L"naked", "nudity", false}, {L"porn", "nudity", false}, {L"playboy", "nudity", false},
    {L"erotic", "nudity", false}, {L"pinup", "nudity", false}, {L"lingerie", "nudity", false}, {L"sexy", "nudity", true},
    // codes
    {L"barcode", "barcode", false}, {L"qrcode", "qr code", false}, {L"qr", "qr code", true}, {L"upc", "barcode", true},
};

std::wstring lower(std::wstring s) {
    if (!s.empty()) CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
    return s;
}

bool isWordChar(wchar_t c) { return IsCharAlphaNumericW(c) != FALSE; }

std::vector<std::wstring> wordsOf(const std::wstring& s) {
    std::vector<std::wstring> out;
    std::wstring cur;
    for (wchar_t c : s) {
        if (isWordChar(c)) cur += c;
        else if (!cur.empty()) out.push_back(std::move(cur)), cur.clear();
    }
    if (!cur.empty()) out.push_back(std::move(cur));
    return out;
}

bool matches(const std::wstring& word, const wchar_t* keyword, bool exact) {
    std::wstring_view k(keyword);
    if (exact || k.size() < 5) {
        if (word == k) return true;
        return word.size() == k.size() + 1 && word.back() == L's' && std::wstring_view(word).substr(0, k.size()) == k;
    }
    return word.find(k) != std::wstring::npos;
}

std::wstring stripDigits(std::wstring w) {
    while (!w.empty() && w.back() >= L'0' && w.back() <= L'9') w.pop_back();
    while (!w.empty() && w.front() >= L'0' && w.front() <= L'9') w.erase(w.begin());
    return w;
}

void addFinding(std::vector<ContentFinding>& out, std::string category, std::string detail, bool soft = false) {
    for (auto& f : out)
        if (f.category == category && f.detail == detail) return;
    out.push_back({std::move(category), std::move(detail), soft});
}

// ---------------------------------------------------------------------------------------------------------------
// Pixels: grayscale, local threshold, runs
// ---------------------------------------------------------------------------------------------------------------
struct Gray {
    int w = 0, h = 0;
    std::vector<uint8_t> v;
};

Gray toGray(const Image& img, int maxDim) {
    Image s = std::max(img.width, img.height) > maxDim ? img.downscaledToFit(maxDim) : img;
    Gray g;
    g.w = s.width;
    g.h = s.height;
    g.v.resize(static_cast<size_t>(g.w) * g.h);
    for (size_t i = 0; i < g.v.size(); ++i) {
        const uint8_t* p = &s.rgba[i * 4];
        int lum = (p[0] * 299 + p[1] * 587 + p[2] * 114) / 1000;
        g.v[i] = static_cast<uint8_t>((lum * p[3] + 128 * (255 - p[3])) / 255); // over mid gray
    }
    return g;
}

Gray transposed(const Gray& g) {
    Gray t;
    t.w = g.h;
    t.h = g.w;
    t.v.resize(g.v.size());
    for (int y = 0; y < g.h; ++y)
        for (int x = 0; x < g.w; ++x) t.v[static_cast<size_t>(x) * t.w + y] = g.v[static_cast<size_t>(y) * g.w + x];
    return t;
}

// 1 = dark, from the mean of a square neighbourhood.
std::vector<uint8_t> binarize(const Gray& g) {
    int r = std::max(6, std::min(g.w, g.h) / 20);
    std::vector<int64_t> integral(static_cast<size_t>(g.w + 1) * (g.h + 1), 0);
    for (int y = 0; y < g.h; ++y) {
        int64_t row = 0;
        for (int x = 0; x < g.w; ++x) {
            row += g.v[static_cast<size_t>(y) * g.w + x];
            integral[static_cast<size_t>(y + 1) * (g.w + 1) + x + 1] = integral[static_cast<size_t>(y) * (g.w + 1) + x + 1] + row;
        }
    }
    std::vector<uint8_t> out(g.v.size());
    for (int y = 0; y < g.h; ++y) {
        int y0 = std::max(0, y - r), y1 = std::min(g.h, y + r + 1);
        for (int x = 0; x < g.w; ++x) {
            int x0 = std::max(0, x - r), x1 = std::min(g.w, x + r + 1);
            int64_t sum = integral[static_cast<size_t>(y1) * (g.w + 1) + x1] - integral[static_cast<size_t>(y0) * (g.w + 1) + x1] -
                          integral[static_cast<size_t>(y1) * (g.w + 1) + x0] + integral[static_cast<size_t>(y0) * (g.w + 1) + x0];
            int64_t area = static_cast<int64_t>(x1 - x0) * (y1 - y0);
            out[static_cast<size_t>(y) * g.w + x] = (static_cast<int64_t>(g.v[static_cast<size_t>(y) * g.w + x]) + 4) * area < sum ? 1 : 0;
        }
    }
    return out;
}

struct Run {
    int x, len;
    bool dark;
};

void rowRuns(const std::vector<uint8_t>& bin, int w, int y, std::vector<Run>& runs) {
    runs.clear();
    const uint8_t* row = &bin[static_cast<size_t>(y) * w];
    int start = 0;
    for (int x = 1; x <= w; ++x)
        if (x == w || row[x] != row[start]) {
            runs.push_back({start, x - start, row[start] != 0});
            start = x;
        }
}

double runMean(const Gray& g, int y, const Run& r) {
    double s = 0;
    for (int x = r.x; x < r.x + r.len; ++x) s += g.v[static_cast<size_t>(y) * g.w + x];
    return s / std::max(1, r.len);
}

// ---------------------------------------------------------------------------------------------------------------
// 1D barcodes: high-contrast stretches of narrow and wide bars with quiet zones, repeated over many rows.
// ---------------------------------------------------------------------------------------------------------------
bool findBarcode(const Gray& g, const char* orientation) {
    std::vector<uint8_t> bin = binarize(g);
    struct Seg {
        int y, x0, x1, n;
    };
    std::vector<Seg> segs;
    std::vector<Run> runs;
    for (int y = 0; y < g.h; ++y) {
        rowRuns(bin, g.w, y, runs);
        int n = static_cast<int>(runs.size());
        for (int m : {1, 2, 3, 4, 5, 6, 8, 10}) {
            int maxLen = static_cast<int>(std::ceil(4.6 * m));
            int i = 0;
            while (i < n) {
                if (runs[static_cast<size_t>(i)].len > maxLen) {
                    ++i;
                    continue;
                }
                int j = i;
                while (j < n && runs[static_cast<size_t>(j)].len <= maxLen) ++j;
                // [i, j): trim to dark ends with a long (quiet) run on each side
                int s = i, e = j - 1;
                if (!runs[static_cast<size_t>(s)].dark) ++s;
                if (e >= 0 && !runs[static_cast<size_t>(e)].dark) --e;
                int count = e - s + 1;
                bool quietBefore = s == i && i > 0 && runs[static_cast<size_t>(i - 1)].len >= 5 * m;
                bool quietAfter = e == j - 1 && j < n && runs[static_cast<size_t>(j)].len >= 5 * m;
                if (count >= 39 && quietBefore && quietAfter) {
                    int mmin = 1 << 30;
                    for (int k = s; k <= e; ++k) mmin = std::min(mmin, runs[static_cast<size_t>(k)].len);
                    if (mmin >= std::max(1, static_cast<int>(0.6 * m)) && mmin <= m) {
                        // Bars AND gaps of a barcode both come in several widths; grilles, grids and stripes repeat one
                        // width for at least one of the two.
                        int wide[2] = {0, 0}, narrow[2] = {0, 0}, num[2] = {0, 0};
                        double darkSum = 0, lightSum = 0;
                        for (int k = s; k <= e; ++k) {
                            const Run& r = runs[static_cast<size_t>(k)];
                            int d = r.dark ? 1 : 0;
                            ++num[d];
                            if (r.len >= 1.8 * mmin) ++wide[d];
                            if (r.len <= 1.4 * mmin) ++narrow[d];
                            double mean = runMean(g, y, r);
                            if (r.dark) darkSum += mean;
                            else lightSum += mean;
                        }
                        double contrast = num[0] && num[1] ? lightSum / num[0] - darkSum / num[1] : 0;
                        bool varied = true;
                        for (int d = 0; d < 2; ++d)
                            varied = varied && wide[d] >= 0.1 * num[d] && narrow[d] >= 0.15 * num[d];
                        if (varied && contrast >= 60)
                            segs.push_back({y, runs[static_cast<size_t>(s)].x, runs[static_cast<size_t>(e)].x + runs[static_cast<size_t>(e)].len, count});
                    }
                }
                i = j;
            }
        }
    }
    // The same stretch must repeat on consecutive rows (bars are tall).
    struct Chain {
        Seg last;
        int rows;
    };
    std::vector<Chain> chains;
    for (const Seg& s : segs) {
        bool attached = false;
        for (Chain& c : chains) {
            if (s.y - c.last.y >= 1 && s.y - c.last.y <= 2 && std::abs(s.x0 - c.last.x0) <= 3 && std::abs(s.x1 - c.last.x1) <= 3 &&
                std::abs(s.n - c.last.n) <= 6) {
                c.last = s;
                ++c.rows;
                attached = true;
                // Product barcodes are at least about a quarter as tall as they are wide.
                if (c.rows >= std::max(10, static_cast<int>(0.25 * (s.x1 - s.x0)))) {
                    if (std::getenv("S2R_SCAN_DEBUG"))
                        logInfo("barcode ({}): x {}..{} y {}..{} bars+gaps {} (image {}x{})", orientation, s.x0, s.x1, s.y - c.rows + 1, s.y, s.n,
                                g.w, g.h);
                    return true;
                }
                break;
            }
        }
        if (!attached) chains.push_back({s, 1});
        if (chains.size() > 4000) chains.erase(chains.begin(), chains.begin() + 2000);
    }
    return false;
}

// ---------------------------------------------------------------------------------------------------------------
// QR codes: three finder patterns (dark:light:dark:light:dark = 1:1:3:1:1 both ways) forming a right angle.
// ---------------------------------------------------------------------------------------------------------------
bool ratioOk(const int c[5]) {
    int total = c[0] + c[1] + c[2] + c[3] + c[4];
    if (total < 7) return false;
    double m = total / 7.0, tol = m * 0.5;
    return std::abs(c[0] - m) < tol && std::abs(c[1] - m) < tol && std::abs(c[2] - 3 * m) < 3 * tol && std::abs(c[3] - m) < tol &&
           std::abs(c[4] - m) < tol;
}

std::optional<double> crossCheckVertical(const std::vector<uint8_t>& bin, int w, int h, int cx, int y, int maxCount, int totalH) {
    auto dark = [&](int yy) { return bin[static_cast<size_t>(yy) * w + cx] != 0; };
    int st[5] = {0, 0, 0, 0, 0};
    int i = y;
    while (i >= 0 && dark(i)) ++st[2], --i;
    if (i < 0) return std::nullopt;
    while (i >= 0 && !dark(i) && st[1] <= maxCount) ++st[1], --i;
    if (i < 0 || st[1] > maxCount) return std::nullopt;
    while (i >= 0 && dark(i) && st[0] <= maxCount) ++st[0], --i;
    if (st[0] > maxCount) return std::nullopt;
    i = y + 1;
    while (i < h && dark(i)) ++st[2], ++i;
    if (i == h) return std::nullopt;
    while (i < h && !dark(i) && st[3] <= maxCount) ++st[3], ++i;
    if (i == h || st[3] > maxCount) return std::nullopt;
    while (i < h && dark(i) && st[4] <= maxCount) ++st[4], ++i;
    if (st[4] > maxCount) return std::nullopt;
    int total = st[0] + st[1] + st[2] + st[3] + st[4];
    if (5 * std::abs(total - totalH) >= 2 * totalH) return std::nullopt;
    if (!ratioOk(st)) return std::nullopt;
    return static_cast<double>(i - st[4] - st[3]) - st[2] / 2.0;
}

bool findQrCode(const Gray& g) {
    std::vector<uint8_t> bin = binarize(g);
    struct Finder {
        double x, y, m;
        int hits;
    };
    std::vector<Finder> finders;
    std::vector<Run> runs;
    for (int y = 0; y < g.h; ++y) {
        rowRuns(bin, g.w, y, runs);
        for (size_t k = 0; k + 4 < runs.size(); ++k) {
            if (!runs[k].dark) continue;
            int c[5] = {runs[k].len, runs[k + 1].len, runs[k + 2].len, runs[k + 3].len, runs[k + 4].len};
            if (!ratioOk(c)) continue;
            int total = c[0] + c[1] + c[2] + c[3] + c[4];
            double cx = runs[k + 2].x + runs[k + 2].len / 2.0;
            auto cy = crossCheckVertical(bin, g.w, g.h, static_cast<int>(cx), y, c[2], total);
            if (!cy) continue;
            double light = (runMean(g, y, runs[k + 1]) + runMean(g, y, runs[k + 3])) / 2;
            double darkV = (runMean(g, y, runs[k]) + runMean(g, y, runs[k + 2]) + runMean(g, y, runs[k + 4])) / 3;
            if (light - darkV < 60) continue;
            double m = total / 7.0;
            bool merged = false;
            for (Finder& f : finders) {
                if (std::hypot(f.x - cx, f.y - *cy) <= 2 * std::max(f.m, m) && std::max(f.m, m) / std::min(f.m, m) < 1.5) {
                    f.x = (f.x * f.hits + cx) / (f.hits + 1);
                    f.y = (f.y * f.hits + *cy) / (f.hits + 1);
                    f.m = (f.m * f.hits + m) / (f.hits + 1);
                    ++f.hits;
                    merged = true;
                    break;
                }
            }
            if (!merged && finders.size() < 400) finders.push_back({cx, *cy, m, 1});
        }
    }
    std::vector<Finder> good;
    for (auto& f : finders)
        if (f.hits >= 2) good.push_back(f);
    if (good.size() > 40) good.resize(40);
    for (size_t a = 0; a < good.size(); ++a)
        for (size_t b = a + 1; b < good.size(); ++b)
            for (size_t c = b + 1; c < good.size(); ++c) {
                const Finder* f[3] = {&good[a], &good[b], &good[c]};
                double mMin = std::min({f[0]->m, f[1]->m, f[2]->m}), mMax = std::max({f[0]->m, f[1]->m, f[2]->m});
                if (mMax / mMin > 1.6) continue;
                double d[3] = {std::hypot(f[0]->x - f[1]->x, f[0]->y - f[1]->y), std::hypot(f[0]->x - f[2]->x, f[0]->y - f[2]->y),
                               std::hypot(f[1]->x - f[2]->x, f[1]->y - f[2]->y)};
                std::sort(d, d + 3);
                double mAvg = (f[0]->m + f[1]->m + f[2]->m) / 3;
                if (d[0] < 10 * mAvg) continue;
                if (d[0] / d[1] < 0.75) continue;
                double hyp = std::sqrt(d[0] * d[0] + d[1] * d[1]);
                if (std::abs(d[2] - hyp) <= 0.15 * hyp) return true;
            }
    return false;
}

// ---------------------------------------------------------------------------------------------------------------
// Blood: dark, saturated red covering much of a decal.
// ---------------------------------------------------------------------------------------------------------------
double bloodFraction(const Image& img) {
    size_t opaque = 0, blood = 0, total = img.rgba.size() / 4;
    for (size_t i = 0; i < total; ++i) {
        const uint8_t* p = &img.rgba[i * 4];
        if (p[3] < 128) continue;
        ++opaque;
        double r = p[0] / 255.0, g = p[1] / 255.0, b = p[2] / 255.0;
        double mx = std::max({r, g, b}), mn = std::min({r, g, b});
        if (mx != r || mx < 0.12 || mx > 0.75) continue;
        double s = mx > 0 ? (mx - mn) / mx : 0;
        if (s < 0.55) continue;
        double hue = 60.0 * (g - b) / std::max(1e-6, mx - mn); // red sector: -60..60
        if (hue <= 14 && hue >= -20) ++blood;
    }
    if (total == 0 || opaque < total * 3 / 100) return 0;
    return static_cast<double>(blood) / static_cast<double>(opaque);
}

// ---------------------------------------------------------------------------------------------------------------
// OCR (Windows.Media.Ocr)
// ---------------------------------------------------------------------------------------------------------------
namespace ocr = winrt::Windows::Media::Ocr;
namespace imaging = winrt::Windows::Graphics::Imaging;

void ensureApartment() {
    thread_local bool done = false;
    if (done) return;
    done = true;
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (...) {
        // Already initialised on this thread.
    }
}

std::vector<ocr::OcrEngine>& enginesForThread() {
    thread_local std::optional<std::vector<ocr::OcrEngine>> engines;
    if (!engines) {
        ensureApartment();
        engines.emplace();
        try {
            ocr::OcrEngine latin{nullptr};
            winrt::Windows::Globalization::Language english(L"en-US");
            if (ocr::OcrEngine::IsLanguageSupported(english)) latin = ocr::OcrEngine::TryCreateFromLanguage(english);
            if (!latin) latin = ocr::OcrEngine::TryCreateFromUserProfileLanguages();
            if (latin) engines->push_back(latin);
            for (auto lang : ocr::OcrEngine::AvailableRecognizerLanguages()) {
                std::wstring tag(lang.LanguageTag());
                if (tag.rfind(L"ru", 0) == 0 || tag.rfind(L"uk", 0) == 0) {
                    if (auto cyr = ocr::OcrEngine::TryCreateFromLanguage(lang)) engines->push_back(cyr);
                    break;
                }
            }
        } catch (const winrt::hresult_error& e) {
            logDebug("OCR unavailable: {}", narrow(std::wstring(e.message())));
        } catch (...) {
        }
    }
    return *engines;
}

// One recognizer pass (the image is at most kOcrSize pixels per side).
std::wstring recognizeOnce(const Image& src, std::vector<ocr::OcrEngine>& engines) {
    std::wstring text;
    try {
        imaging::SoftwareBitmap bmp(imaging::BitmapPixelFormat::Bgra8, src.width, src.height, imaging::BitmapAlphaMode::Premultiplied);
        uint32_t bytes = static_cast<uint32_t>(src.width) * src.height * 4;
        winrt::Windows::Storage::Streams::Buffer buf(bytes);
        buf.Length(bytes);
        uint8_t* dst = buf.data();
        for (size_t i = 0; i < static_cast<size_t>(src.width) * src.height; ++i) {
            const uint8_t* p = &src.rgba[i * 4];
            int a = p[3];
            // Over mid gray, so dark and light text both stay visible.
            dst[i * 4 + 0] = static_cast<uint8_t>((p[2] * a + 128 * (255 - a)) / 255);
            dst[i * 4 + 1] = static_cast<uint8_t>((p[1] * a + 128 * (255 - a)) / 255);
            dst[i * 4 + 2] = static_cast<uint8_t>((p[0] * a + 128 * (255 - a)) / 255);
            dst[i * 4 + 3] = 255;
        }
        bmp.CopyFromBuffer(buf);
        for (auto& engine : engines) {
            auto result = engine.RecognizeAsync(bmp).get();
            for (auto line : result.Lines()) {
                text += std::wstring(line.Text());
                text += L'\n';
            }
        }
    } catch (const winrt::hresult_error& e) {
        logDebug("OCR failed: {}", narrow(std::wstring(e.message())));
    }
    return text;
}

Image cropped(const Image& img, int x0, int y0, int w, int h) {
    Image c;
    c.width = w;
    c.height = h;
    c.rgba.resize(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y)
        std::memcpy(&c.rgba[static_cast<size_t>(y) * w * 4], &img.rgba[(static_cast<size_t>(y0 + y) * img.width + x0) * 4],
                    static_cast<size_t>(w) * 4);
    return c;
}

// Windows' recognizer reads little or nothing on large, busy images: a 2048 px poster gave gibberish where the same
// image at 1024 px read every line ("CHATKA", "VODKA", ...). Small print, on the other hand, needs more pixels (a can
// label's "alcoholic" was only read enlarged). So every image is read twice: whole at most 1024 px (small ones
// enlarged 2x), and in detail: at least 2048 px (enlarged up to 2x), in overlapping 1024 px tiles.
constexpr int kOcrSize = 1024;

std::wstring recognizeText(const Image& img) {
    auto& engines = enginesForThread();
    if (engines.empty() || img.empty()) return {};
    std::wstring out;
    std::set<std::wstring> seen;
    auto add = [&](const std::wstring& text) {
        size_t pos = 0;
        while (pos < text.size()) {
            size_t nl = text.find(L'\n', pos);
            std::wstring line = text.substr(pos, nl == std::wstring::npos ? std::wstring::npos : nl - pos);
            pos = nl == std::wstring::npos ? text.size() : nl + 1;
            if (!line.empty() && seen.insert(line).second) out += line + L'\n';
        }
    };
    const int w = img.width, h = img.height, maxDim = std::max(w, h);
    if (maxDim > kOcrSize) add(recognizeOnce(img.downscaledToFit(kOcrSize), engines));
    else if (maxDim * 2 <= kOcrSize) add(recognizeOnce(img.resized(w * 2, h * 2), engines));
    else add(recognizeOnce(img, engines));
    // Detail pass: images up to 1024 px are enlarged 2x first (tiny ones are already enlarged in the whole pass).
    Image enlarged;
    const Image* detail = &img;
    if (maxDim <= kOcrSize && maxDim * 2 > kOcrSize) {
        enlarged = img.resized(w * 2, h * 2);
        detail = &enlarged;
    }
    if (std::max(detail->width, detail->height) > kOcrSize) {
        const int dw = detail->width, dh = detail->height;
        // Tile starts every half tile; the last one is moved back to end at the edge.
        auto starts = [](int n) {
            std::vector<int> v;
            for (int p = 0;; p += kOcrSize / 2) {
                if (p + kOcrSize >= n) {
                    v.push_back(std::max(0, n - kOcrSize));
                    break;
                }
                v.push_back(p);
            }
            return v;
        };
        for (int y : starts(dh))
            for (int x : starts(dw)) add(recognizeOnce(cropped(*detail, x, y, std::min(kOcrSize, dw), std::min(kOcrSize, dh)), engines));
    }
    return out;
}

// ---------------------------------------------------------------------------------------------------------------
// Cache of pixel scans
// ---------------------------------------------------------------------------------------------------------------
std::optional<PixelScan> readScan(const std::filesystem::path& file) {
    auto t = readFileText(file);
    if (!t) return std::nullopt;
    PixelScan s;
    auto lines = split(*t, '\n', false);
    if (lines.size() < 4 || lines[0] != std::format("v{}", kScanVersion)) return std::nullopt;
    s.qrCode = lines[1] == "qr 1";
    s.barcode = lines[2] == "barcode 1";
    s.bloodFraction = lines[3].size() > 6 ? std::atof(lines[3].c_str() + 6) : 0.0;
    std::string text;
    for (size_t i = 5; i < lines.size(); ++i) text += lines[i] + "\n";
    s.text = widen(text);
    return s;
}

// Cached CLIP embeddings ("<hash>.clip": magic + 512 floats). They depend only on the pixels and the model.
constexpr char kClipMagic[8] = {'S', '2', 'R', 'C', 'L', 'I', 'P', '1'};

std::optional<std::vector<float>> readEmbedding(const std::filesystem::path& file) {
    std::error_code ec;
    if (file.empty() || !std::filesystem::exists(file, ec)) return std::nullopt;
    try {
        auto bytes = readFileBytes(file);
        if (bytes.size() != sizeof(kClipMagic) + 512 * sizeof(float) || std::memcmp(bytes.data(), kClipMagic, sizeof(kClipMagic)) != 0)
            return std::nullopt;
        std::vector<float> e(512);
        std::memcpy(e.data(), bytes.data() + sizeof(kClipMagic), 512 * sizeof(float));
        return e;
    } catch (...) {
        return std::nullopt;
    }
}

void writeEmbedding(const std::filesystem::path& file, const std::vector<float>& e) {
    if (file.empty() || e.size() != 512) return;
    std::vector<uint8_t> bytes(sizeof(kClipMagic) + 512 * sizeof(float));
    std::memcpy(bytes.data(), kClipMagic, sizeof(kClipMagic));
    std::memcpy(bytes.data() + sizeof(kClipMagic), e.data(), 512 * sizeof(float));
    try {
        writeFileBytes(file, bytes);
    } catch (...) {
    }
}

void writeScan(const std::filesystem::path& file, const PixelScan& s) {
    std::string t = std::format("v{}\nqr {}\nbarcode {}\nblood {:.4f}\ntext\n{}", kScanVersion, s.qrCode ? 1 : 0, s.barcode ? 1 : 0,
                                s.bloodFraction, narrow(s.text));
    try {
        writeFileText(file, t);
    } catch (...) {
    }
}

} // namespace

// =================================================================================================================

ContentChecker::ContentChecker(std::filesystem::path cacheDir, const std::string& extraWords) : cacheDir_(std::move(cacheDir)) {
    std::string cur;
    auto flush = [&] {
        if (!cur.empty()) extraWords_.push_back(lower(widen(cur)));
        cur.clear();
    };
    for (char c : extraWords) {
        if (c == ',' || c == ';' || c == '\n' || c == '\r' || c == '\t' || c == ' ') flush();
        else cur += c;
    }
    flush();
    std::error_code ec;
    if (!cacheDir_.empty()) std::filesystem::create_directories(cacheDir_, ec);
}

std::wstring ContentChecker::ocrText(const Image& image) { return recognizeText(image); }

bool ContentChecker::ocrAvailable() { return !enginesForThread().empty(); }

std::string ContentChecker::ocrLanguages() {
    std::string out;
    try {
        ensureApartment();
        for (auto lang : ocr::OcrEngine::AvailableRecognizerLanguages()) {
            if (!out.empty()) out += ", ";
            out += narrow(std::wstring(lang.LanguageTag()));
        }
    } catch (...) {
    }
    return out;
}

std::vector<ContentFinding> ContentChecker::checkNames(const std::vector<std::string>& names) const {
    std::vector<ContentFinding> out;
    std::set<std::wstring> seen; // report each keyword once (texture and material names usually repeat it)
    for (const std::string& name : names) {
        for (const std::wstring& raw : wordsOf(lower(widen(name)))) {
            std::wstring word = stripDigits(raw);
            for (const Keyword& k : kNameWords)
                if ((matches(word, k.word, k.exact) || (!k.exact && matches(raw, k.word, false))) && seen.insert(k.word).second)
                    addFinding(out, k.category, std::format("name '{}' in {}", narrow(k.word), name));
            for (const std::wstring& extra : extraWords_)
                if (matches(word, extra.c_str(), extra.size() < 5) && seen.insert(extra).second)
                    addFinding(out, "blocked word", std::format("name '{}' in {}", narrow(extra), name));
        }
    }
    return out;
}

void ContentChecker::evaluateText(const std::wstring& text, std::vector<ContentFinding>& out) const {
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find(L'\n', start);
        if (end == std::wstring::npos) end = text.size();
        std::wstring line = text.substr(start, end - start);
        start = end + 1;
        std::wstring low = lower(line);
        for (const std::wstring& word : wordsOf(low)) {
            for (const Keyword& k : kTextWords)
                if (matches(word, k.word, k.exact)) addFinding(out, k.category, std::format("text '{}'", narrow(word)));
            for (const std::wstring& extra : extraWords_)
                if (matches(word, extra.c_str(), extra.size() < 5)) addFinding(out, "blocked word", std::format("text '{}'", narrow(word)));
        }
        // Links and e-mail addresses.
        std::wstring token;
        auto checkToken = [&](std::wstring t) {
            while (!t.empty() && !isWordChar(t.back())) t.pop_back();
            while (!t.empty() && !isWordChar(t.front())) t.erase(t.begin());
            if (t.size() < 5) return;
            bool link = t.find(L"www.") != std::wstring::npos || t.rfind(L"http", 0) == 0 ||
                        (t.find(L'@') != std::wstring::npos && t.find(L'.') != std::wstring::npos);
            static const wchar_t* tlds[] = {L".com", L".net", L".org", L".ru", L".gg", L".tv", L".io", L".co.uk", L".de", L".info"};
            for (auto tld : tlds) {
                std::wstring_view tv(tld);
                if (t.size() > tv.size() + 1 && std::wstring_view(t).substr(t.size() - tv.size()) == tv) link = true;
            }
            if (link) addFinding(out, "link", std::format("text '{}'", narrow(t)));
        };
        for (wchar_t c : low) {
            if (c == L' ' || c == L'\t') {
                checkToken(token);
                token.clear();
            } else {
                token += c;
            }
        }
        checkToken(token);
        // Long numbers: barcode digits, phone numbers.
        int run = 0, best = 0;
        for (size_t i = 0; i < low.size(); ++i) {
            wchar_t c = low[i];
            if (c >= L'0' && c <= L'9') best = std::max(best, ++run);
            else if (!(c == L'-' && run > 0 && i + 1 < low.size() && low[i + 1] >= L'0' && low[i + 1] <= L'9')) run = 0;
        }
        if (best >= 10) addFinding(out, "number", std::format("text '{}' (barcode digits or phone number)", narrow(line)), true);
    }
}

PixelScan ContentChecker::scanPixels(const Image& image, bool decal) const {
    PixelScan s;
    Gray g = toGray(image, 1024);
    s.qrCode = findQrCode(g);
    s.barcode = findBarcode(g, "rows") || findBarcode(transposed(g), "columns (x/y swapped)");
    if (decal) s.bloodFraction = bloodFraction(image);
    s.text = recognizeText(image);
    return s;
}

std::vector<ContentFinding> ContentChecker::check(const Image& image, const std::string& contentHash, const std::vector<std::string>& names,
                                                  bool decal) {
    std::vector<ContentFinding> out = checkNames(names);
    PixelScan s;
    std::filesystem::path file = cacheDir_.empty() ? std::filesystem::path() : cacheDir_ / utf8ToPath(std::format("{}_{}.txt", contentHash, decal ? "d" : "o"));
    std::optional<PixelScan> cached = file.empty() ? std::nullopt : readScan(file);
    if (cached) {
        s = std::move(*cached);
    } else {
        s = scanPixels(image, decal);
        if (!file.empty()) writeScan(file, s);
    }
    if (s.qrCode) addFinding(out, "qr code", "QR code pattern");
    if (s.barcode) addFinding(out, "barcode", "barcode pattern");
    // Image model (blood / gore, alcohol, tobacco, drugs) plus your reviews; the color hint for blood only when the model
    // is not installed. The image is the one that would be uploaded: its alpha is transparency (opaque textures have none).
    std::optional<std::vector<float>> embedding;
    if (imageModelAvailable()) {
        std::filesystem::path efile = file.empty() ? std::filesystem::path() : cacheDir_ / utf8ToPath(contentHash + ".clip");
        embedding = readEmbedding(efile);
        if (!embedding) {
            embedding = clipEmbedding(image, true);
            if (embedding) writeEmbedding(efile, *embedding);
        }
    }
    if (embedding) {
        auto review = GoreReviews::instance().nearest(*embedding);
        auto shortName = [](const std::string& path) { return path.substr(path.find_last_of('/') + 1); };
        if (review && review->bad) {
            addFinding(out, review->category.empty() ? "image" : review->category,
                       std::format("like {}, which you marked as a problem (image model, {:.0f}% similar)", shortName(review->texture),
                                   review->similarity * 100));
        } else if (!review) { // a "not a problem" review of a very similar image: the model's scores are not used
            ImageScore sc = scoreFromEmbedding(*embedding);
            for (int g = 0; g < kImageGroups; ++g) {
                float p = sc.group[g];
                if (p < imageGroupSoft(g)) continue;
                bool soft = p < imageGroupHard(g);
                std::string category = std::string(imageCategoryName(sc.leadingCategory(g))) + (soft ? "?" : "");
                addFinding(out, category,
                           std::format("{} {} (image model {:.0f}%, closest: {})", soft ? "may show" : "shows", imageGroupWhat(g), p * 100,
                                       sc.topText()),
                           soft);
            }
        }
    } else if (decal && s.bloodFraction >= kBloodThreshold) {
        addFinding(out, "gore?", std::format("dark red covering {:.0f}% of the decal (blood or red paint?)", s.bloodFraction * 100), true);
    }
    evaluateText(s.text, out);
    return out;
}

std::string describeFindings(const std::vector<ContentFinding>& findings) {
    std::string out;
    for (auto& f : findings) {
        if (!out.empty()) out += "; ";
        out += f.category + ": " + f.detail;
    }
    return out;
}

bool hasHardFinding(const std::vector<ContentFinding>& findings) {
    for (auto& f : findings)
        if (!f.soft) return true;
    return false;
}

Image blurredForUpload(const Image& image) {
    if (image.empty()) return image;
    Image tiny = image.downscaledToFit(8);
    int w = 64, h = 64;
    if (image.width >= image.height) h = std::max(4, 64 * image.height / image.width);
    else w = std::max(4, 64 * image.width / image.height);
    return tiny.resized(w, h);
}

} // namespace s2r
