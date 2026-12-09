// SPDX-License-Identifier: GPL-3.0-or-later

#include "colour.hpp"

#include <cstdio>

namespace lve {

namespace {

bool jpeg_format(AVPixelFormat f) {
    return f == AV_PIX_FMT_YUVJ420P || f == AV_PIX_FMT_YUVJ422P || f == AV_PIX_FMT_YUVJ444P ||
           f == AV_PIX_FMT_YUVJ440P || f == AV_PIX_FMT_YUVJ411P;
}

bool rgb_format(AVPixelFormat f) {
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(f);
    return d && (d->flags & AV_PIX_FMT_FLAG_RGB);
}

bool family_601(AVColorSpace m) {
    return m == AVCOL_SPC_BT470BG || m == AVCOL_SPC_SMPTE170M || m == AVCOL_SPC_FCC || m == AVCOL_SPC_SMPTE240M;
}

// The colorspace filter's names for a matrix.
const char *cs_matrix(AVColorSpace m) {
    switch (m) {
    case AVCOL_SPC_BT470BG:
        return "bt470bg";
    case AVCOL_SPC_SMPTE170M:
        return "smpte170m";
    case AVCOL_SPC_SMPTE240M:
        return "smpte240m";
    case AVCOL_SPC_FCC:
        return "fcc";
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL:
        return "bt2020ncl";
    default:
        return "bt709";
    }
}

}  // namespace

ColourTags resolve_colour(ColourTags t, int w, int h, AVPixelFormat fmt) {
    const bool hd = w >= 1280 || h > 576;
    if (rgb_format(fmt)) {
        // RGB sources (PNG/TIFF sequences, some screen captures): the matrix
        // is the one the conversion uses, the range is full.
        t.matrix = AVCOL_SPC_BT709;
        t.range = AVCOL_RANGE_JPEG;
    }
    if (t.matrix == AVCOL_SPC_UNSPECIFIED || t.matrix == AVCOL_SPC_RESERVED || t.matrix == AVCOL_SPC_RGB) {
        if (t.primaries == AVCOL_PRI_BT2020)
            t.matrix = AVCOL_SPC_BT2020_NCL;
        else if (t.primaries == AVCOL_PRI_BT470BG)
            t.matrix = AVCOL_SPC_BT470BG;
        else if (t.primaries == AVCOL_PRI_SMPTE170M)
            t.matrix = AVCOL_SPC_SMPTE170M;
        else if (t.primaries == AVCOL_PRI_BT709)
            t.matrix = AVCOL_SPC_BT709;
        else
            t.matrix = hd ? AVCOL_SPC_BT709 : (h == 576 ? AVCOL_SPC_BT470BG : AVCOL_SPC_SMPTE170M);
    }
    if (t.range == AVCOL_RANGE_UNSPECIFIED)
        t.range = jpeg_format(fmt) ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    if (t.primaries == AVCOL_PRI_UNSPECIFIED || t.primaries == AVCOL_PRI_RESERVED || t.primaries == AVCOL_PRI_RESERVED0) {
        if (t.matrix == AVCOL_SPC_BT2020_NCL || t.matrix == AVCOL_SPC_BT2020_CL)
            t.primaries = AVCOL_PRI_BT2020;
        else if (t.matrix == AVCOL_SPC_BT470BG)
            t.primaries = AVCOL_PRI_BT470BG;
        else if (family_601(t.matrix))
            t.primaries = AVCOL_PRI_SMPTE170M;
        else
            t.primaries = AVCOL_PRI_BT709;
    }
    if (t.trc == AVCOL_TRC_UNSPECIFIED || t.trc == AVCOL_TRC_RESERVED || t.trc == AVCOL_TRC_RESERVED0)
        t.trc = t.primaries == AVCOL_PRI_BT2020 ? AVCOL_TRC_BT2020_10 : AVCOL_TRC_BT709;
    return t;
}

ColourTags interpret_colour(ColourTags t, int space, int range) {
    switch (space) {
    case 1:
        t.matrix = AVCOL_SPC_BT709;
        t.primaries = AVCOL_PRI_BT709;
        t.trc = AVCOL_TRC_BT709;
        break;
    case 2:
        t.matrix = AVCOL_SPC_SMPTE170M;
        t.primaries = AVCOL_PRI_SMPTE170M;
        t.trc = AVCOL_TRC_SMPTE170M;
        break;
    case 3:
        t.matrix = AVCOL_SPC_BT2020_NCL;
        t.primaries = AVCOL_PRI_BT2020;
        t.trc = AVCOL_TRC_BT2020_10;
        break;
    case 4:
        t.matrix = AVCOL_SPC_BT2020_NCL;
        t.primaries = AVCOL_PRI_BT2020;
        t.trc = AVCOL_TRC_SMPTE2084;
        break;
    case 5:
        t.matrix = AVCOL_SPC_BT2020_NCL;
        t.primaries = AVCOL_PRI_BT2020;
        t.trc = AVCOL_TRC_ARIB_STD_B67;
        break;
    default:
        break;
    }
    if (range == 1)
        t.range = AVCOL_RANGE_MPEG;
    else if (range == 2)
        t.range = AVCOL_RANGE_JPEG;
    return t;
}

Gamut gamut_of(const ColourTags &t) {
    if (t.primaries == AVCOL_PRI_BT2020)
        return Gamut::Rec2020;
    if (t.primaries == AVCOL_PRI_SMPTE432 || t.primaries == AVCOL_PRI_SMPTE431)
        return Gamut::P3;
    // BT.601 (SMPTE 170M / EBU) primaries are within a few percent of BT.709
    // and every player treats them as the same; only the matrix differs.
    return Gamut::Rec709;
}

Transfer transfer_of(const ColourTags &t) {
    if (t.trc == AVCOL_TRC_SMPTE2084)
        return Transfer::PQ;
    if (t.trc == AVCOL_TRC_ARIB_STD_B67)
        return Transfer::HLG;
    return Transfer::SDR;
}

bool is_full_range(const ColourTags &t) { return t.range == AVCOL_RANGE_JPEG; }

const char *matrix_opt(AVColorSpace m) {
    switch (m) {
    case AVCOL_SPC_BT470BG:
        return "bt470bg";
    case AVCOL_SPC_SMPTE170M:
        return "smpte170m";
    case AVCOL_SPC_SMPTE240M:
        return "smpte240m";
    case AVCOL_SPC_FCC:
        return "fcc";
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL:
        return "bt2020";
    default:
        return "bt709";
    }
}

AVPixelFormat working_format(int depth, int chroma) {
    if (depth > 8)
        return chroma == 444 ? AV_PIX_FMT_YUV444P10LE : chroma == 422 ? AV_PIX_FMT_YUV422P10LE : AV_PIX_FMT_YUV420P10LE;
    return chroma == 444 ? AV_PIX_FMT_YUV444P : chroma == 422 ? AV_PIX_FMT_YUV422P : AV_PIX_FMT_YUV420P;
}

AVPixelFormat working_alpha_format(int depth, int chroma) {
    if (depth > 8)
        return chroma == 444 ? AV_PIX_FMT_YUVA444P10LE
                             : chroma == 422 ? AV_PIX_FMT_YUVA422P10LE : AV_PIX_FMT_YUVA420P10LE;
    return chroma == 444 ? AV_PIX_FMT_YUVA444P : chroma == 422 ? AV_PIX_FMT_YUVA422P : AV_PIX_FMT_YUVA420P;
}

const char *overlay_format(int depth, int chroma) {
    if (depth > 8)
        return chroma == 444 ? "yuv444p10" : chroma == 422 ? "yuv422p10" : "yuv420p10";
    return chroma == 444 ? "yuv444" : chroma == 422 ? "yuv422" : "yuv420";
}

std::string range_args(const ColourTags &t) {
    return std::string("in_range=") + (is_full_range(t) ? "pc" : "tv") + ":out_range=tv";
}

std::string to_working(const ColourTags &t, AVPixelFormat work) {
    const char *wf = av_get_pix_fmt_name(work);
    const Transfer tr = transfer_of(t);
    const Gamut g = gamut_of(t);
    char buf[512];
    if (tr != Transfer::SDR) {
        // HDR to SDR: linearise, map BT.2020 to BT.709, tone map (Hable,
        // no desaturation), back to BT.709 gamma. The layer is limited range
        // here already.
        std::snprintf(buf, sizeof buf,
                      "zscale=transferin=%s:primariesin=%s:matrixin=%s:rangein=limited:t=linear:npl=100,"
                      "format=gbrpf32le,zscale=p=709,tonemap=tonemap=hable:desat=0,"
                      "zscale=t=709:m=709:r=limited,format=%s",
                      tr == Transfer::PQ ? "smpte2084" : "arib-std-b67",
                      g == Gamut::Rec2020 ? "2020" : g == Gamut::P3 ? "smpte432" : "709",
                      t.matrix == AVCOL_SPC_BT2020_NCL || t.matrix == AVCOL_SPC_BT2020_CL ? "2020_ncl" : matrix_opt(t.matrix),
                      wf);
        return buf;
    }
    if (g == Gamut::Rec709 && t.matrix == AVCOL_SPC_BT709)
        return {};
    if (g == Gamut::Rec709) {
        // Matrix only (BT.601 SD video): the primaries are treated as BT.709.
        std::snprintf(buf, sizeof buf,
                      "colorspace=ispace=%s:iprimaries=bt709:itrc=bt709:irange=tv:space=bt709:primaries=bt709:"
                      "trc=bt709:range=tv",
                      cs_matrix(t.matrix));
        return buf;
    }
    // Wide gamut SDR (BT.2020, P3): matrix and primaries.
    std::snprintf(buf, sizeof buf,
                  "colorspace=ispace=%s:iprimaries=%s:itrc=%s:irange=tv:space=bt709:primaries=bt709:trc=bt709:range=tv",
                  cs_matrix(t.matrix), g == Gamut::Rec2020 ? "bt2020" : "smpte432",
                  g == Gamut::Rec2020 ? "bt2020-10" : "bt709");
    return buf;
}

std::string working_to_rgb(bool fast) {
    // fast: the preview's display conversion (about 2 ms a 1080p frame
    // cheaper; within one code value of the accurate one).
    return fast ? "scale=in_color_matrix=bt709:in_range=tv:out_color_matrix=bt709:out_range=pc:flags=bilinear"
                : "scale=in_color_matrix=bt709:in_range=tv:out_color_matrix=bt709:out_range=pc:flags=bilinear+accurate_rnd+full_chroma_int";
}
std::string rgb_to_working() {
    return "scale=in_color_matrix=bt709:in_range=pc:out_color_matrix=bt709:out_range=tv:flags=bicubic+accurate_rnd";
}

std::string colour_label(const ColourTags &t) {
    std::string s;
    const Transfer tr = transfer_of(t);
    if (t.matrix == AVCOL_SPC_BT2020_NCL || t.matrix == AVCOL_SPC_BT2020_CL || gamut_of(t) == Gamut::Rec2020)
        s = "BT.2020";
    else if (family_601(t.matrix))
        s = "BT.601";
    else if (gamut_of(t) == Gamut::P3)
        s = "Display P3";
    else
        s = "BT.709";
    if (tr == Transfer::PQ)
        s += " PQ (HDR)";
    else if (tr == Transfer::HLG)
        s += " HLG (HDR)";
    s += is_full_range(t) ? " \u00b7 full range" : " \u00b7 limited range";
    return s;
}

}  // namespace lve
