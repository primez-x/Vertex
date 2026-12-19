#include "area_exterior_styling.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <numbers>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

namespace sketch::desktop {
namespace {

constexpr double kOverlapTolerance = 2e-3;
constexpr double kDirectionTolerance = 1e-4;
constexpr double kMinPieceLength = 1e-3;
constexpr double kStraightSweepEps = 1e-6;

bool is_closed_area_type(const QString& type) {
    return type == QStringLiteral("measurement_boundary") ||
           type == QStringLiteral("boundary") ||
           type == QStringLiteral("room_boundary");
}

struct ArcParams {
    Vec2 center{};
    double radius{};
    double start_angle{};
    double sweep{};
};

std::optional<ArcParams> decode_arc(const Segment& seg) {
    if (std::abs(seg.sweep_radians) <= kStraightSweepEps) return std::nullopt;
    const double dx = seg.end.x - seg.start.x;
    const double dy = seg.end.y - seg.start.y;
    const double chord = std::hypot(dx, dy);
    if (!std::isfinite(chord) || chord <= 1e-9) return std::nullopt;
    const double half_sweep = seg.sweep_radians * 0.5;
    const double sin_half = std::sin(half_sweep);
    if (std::abs(sin_half) <= 1e-9) return std::nullopt;
    const double radius = std::abs(chord / (2.0 * sin_half));
    if (!std::isfinite(radius) || radius <= 1e-9) return std::nullopt;
    const double mid_x = (seg.start.x + seg.end.x) * 0.5;
    const double mid_y = (seg.start.y + seg.end.y) * 0.5;
    const double signed_offset = (chord * 0.5) / std::tan(half_sweep);
    const double left_x = -dy / chord;
    const double left_y = dx / chord;
    const Vec2 center{mid_x + left_x * signed_offset, mid_y + left_y * signed_offset};
    const double start_angle = std::atan2(seg.start.y - center.y, seg.start.x - center.x);
    return ArcParams{center, radius, start_angle, seg.sweep_radians};
}

double wrap_angle_positive(double angle) {
    constexpr double kTwoPi = 2.0 * std::numbers::pi;
    double result = std::fmod(angle, kTwoPi);
    if (result < 0.0) result += kTwoPi;
    return result;
}

Vec2 point_on_segment(const Segment& seg, double t) {
    if (std::abs(seg.sweep_radians) <= kStraightSweepEps) {
        return {seg.start.x + (seg.end.x - seg.start.x) * t,
                seg.start.y + (seg.end.y - seg.start.y) * t};
    }
    const auto arc = decode_arc(seg);
    if (!arc) {
        return {seg.start.x + (seg.end.x - seg.start.x) * t,
                seg.start.y + (seg.end.y - seg.start.y) * t};
    }
    const double angle = arc->start_angle + arc->sweep * t;
    return {arc->center.x + arc->radius * std::cos(angle),
            arc->center.y + arc->radius * std::sin(angle)};
}

Segment slice_segment(const Segment& seg, double t0, double t1) {
    return Segment{point_on_segment(seg, t0), point_on_segment(seg, t1),
                   seg.sweep_radians * (t1 - t0)};
}

struct Interval {
    double a{};
    double b{};
};

std::vector<Interval> merge_intervals(std::vector<Interval> items) {
    if (items.empty()) return {};
    std::sort(items.begin(), items.end(), [](const Interval& lhs, const Interval& rhs) {
        return lhs.a < rhs.a || (lhs.a == rhs.a && lhs.b < rhs.b);
    });
    std::vector<Interval> merged;
    merged.push_back(items.front());
    for (std::size_t i = 1; i < items.size(); ++i) {
        if (items[i].a <= merged.back().b + 1e-6) {
            merged.back().b = std::max(merged.back().b, items[i].b);
        } else {
            merged.push_back(items[i]);
        }
    }
    return merged;
}

bool bounds_overlap(const Bounds2& a, const Bounds2& b) {
    return a.maximum.x + kOverlapTolerance >= b.minimum.x &&
           b.maximum.x + kOverlapTolerance >= a.minimum.x &&
           a.maximum.y + kOverlapTolerance >= b.minimum.y &&
           b.maximum.y + kOverlapTolerance >= a.minimum.y;
}

double signed_area_of_boundary(const Boundary& segments) {
    double area = 0.0;
    for (const auto& seg : segments) {
        area += 0.5 * (seg.start.x * seg.end.y - seg.end.x * seg.start.y);
        if (const auto arc = decode_arc(seg)) {
            area += 0.5 * arc->radius * arc->radius * (arc->sweep - std::sin(arc->sweep));
        }
    }
    return area;
}

void compare_straight_segments(const Segment& s, double winding_s,
                               const Segment& t, double winding_t,
                               std::vector<Interval>& s_shared,
                               std::vector<Interval>& t_shared) {
    const double sdx = s.end.x - s.start.x;
    const double sdy = s.end.y - s.start.y;
    const double slen = std::hypot(sdx, sdy);
    const double tdx = t.end.x - t.start.x;
    const double tdy = t.end.y - t.start.y;
    const double tlen = std::hypot(tdx, tdy);
    if (!std::isfinite(slen) || !std::isfinite(tlen) || slen <= kMinPieceLength || tlen <= kMinPieceLength)
        return;

    const double sux = sdx / slen;
    const double suy = sdy / slen;
    const double tux = tdx / tlen;
    const double tuy = tdy / tlen;
    if (std::abs(sux * tuy - suy * tux) > kDirectionTolerance) return;
    // Only side-by-side areas (interiors on opposite sides of the shared edge)
    // produce a shared interior separator. Nested or coincident outlines keep
    // their exterior stroke.
    const double oriented_dot = (sux * tux + suy * tuy) * (winding_s * winding_t);
    if (oriented_dot >= -0.5) return;

    const double perp_start = std::abs((t.start.x - s.start.x) * (-suy) + (t.start.y - s.start.y) * sux);
    const double perp_end = std::abs((t.end.x - s.start.x) * (-suy) + (t.end.y - s.start.y) * sux);
    if (perp_start > kOverlapTolerance || perp_end > kOverlapTolerance) return;

    const double u0 = ((t.start.x - s.start.x) * sux + (t.start.y - s.start.y) * suy) / slen;
    const double u1 = ((t.end.x - s.start.x) * sux + (t.end.y - s.start.y) * suy) / slen;
    const double sa = std::max(0.0, std::min(u0, u1));
    const double sb = std::min(1.0, std::max(u0, u1));
    if ((sb - sa) * slen <= kMinPieceLength) return;

    const double v0 = ((s.start.x - t.start.x) * tux + (s.start.y - t.start.y) * tuy) / tlen;
    const double v1 = ((s.end.x - t.start.x) * tux + (s.end.y - t.start.y) * tuy) / tlen;
    const double ta = std::max(0.0, std::min(v0, v1));
    const double tb = std::min(1.0, std::max(v0, v1));
    if ((tb - ta) * tlen <= kMinPieceLength) return;

    s_shared.push_back({sa, sb});
    t_shared.push_back({ta, tb});
}

void compare_arc_segments(const Segment& s, double winding_s,
                          const Segment& t, double winding_t,
                          std::vector<Interval>& s_shared,
                          std::vector<Interval>& t_shared) {
    const auto arc_s = decode_arc(s);
    const auto arc_t = decode_arc(t);
    if (!arc_s || !arc_t) return;
    if (std::hypot(arc_s->center.x - arc_t->center.x, arc_s->center.y - arc_t->center.y) > kOverlapTolerance)
        return;
    if (std::abs(arc_s->radius - arc_t->radius) > kOverlapTolerance) return;
    // Side-by-side areas traverse a shared arc with opposite interior-on-left
    // tangents. Same-side nested or coincident arcs keep exterior strokes.
    if ((arc_s->sweep * winding_s) * (arc_t->sweep * winding_t) >= 0.0) return;

    constexpr double kTwoPi = 2.0 * std::numbers::pi;
    const auto normalized_span = [](const ArcParams& arc) -> std::pair<double, double> {
        const double a0 = wrap_angle_positive(arc.start_angle);
        const double a1 = a0 + arc.sweep;
        return arc.sweep > 0.0 ? std::pair{a0, a1} : std::pair{a1, a0};
    };
    const auto [s_lo, s_hi] = normalized_span(*arc_s);
    const auto [t_lo_raw, t_hi_raw] = normalized_span(*arc_t);

    for (double shift : {-kTwoPi, 0.0, kTwoPi}) {
        const double lo = std::max(s_lo, t_lo_raw + shift);
        const double hi = std::min(s_hi, t_hi_raw + shift);
        if ((hi - lo) * arc_s->radius <= kMinPieceLength) continue;

        const double s_span = std::abs(arc_s->sweep);
        const double t_span = std::abs(arc_t->sweep);
        double sa = (lo - s_lo) / s_span;
        double sb = (hi - s_lo) / s_span;
        if (arc_s->sweep < 0.0) {
            const double flipped_a = 1.0 - sb;
            const double flipped_b = 1.0 - sa;
            sa = flipped_a;
            sb = flipped_b;
        }
        double ta = (lo - (t_lo_raw + shift)) / t_span;
        double tb = (hi - (t_lo_raw + shift)) / t_span;
        if (arc_t->sweep < 0.0) {
            const double flipped_a = 1.0 - tb;
            const double flipped_b = 1.0 - ta;
            ta = flipped_a;
            tb = flipped_b;
        }
        s_shared.push_back({std::clamp(sa, 0.0, 1.0), std::clamp(sb, 0.0, 1.0)});
        t_shared.push_back({std::clamp(ta, 0.0, 1.0), std::clamp(tb, 0.0, 1.0)});
    }
}

using SeparatorKey = std::tuple<std::int64_t, std::int64_t, std::int64_t, std::int64_t, std::int64_t>;

SeparatorKey canonical_separator_key(const Segment& seg) {
    const auto quant = [](double v) { return static_cast<std::int64_t>(std::llround(v * 1000.0)); };
    auto ax = quant(seg.start.x);
    auto ay = quant(seg.start.y);
    auto bx = quant(seg.end.x);
    auto by = quant(seg.end.y);
    auto sweep = quant(seg.sweep_radians * 1000.0);
    if (std::tie(bx, by) < std::tie(ax, ay)) {
        std::swap(ax, bx);
        std::swap(ay, by);
        sweep = -sweep;
    }
    return {ax, ay, bx, by, sweep};
}

} // namespace

void apply_exterior_area_outline_styling(
    std::vector<CanvasEntity>& entities,
    const std::set<std::string, std::less<>>& explicit_override_ids) {
    struct AreaRef {
        std::size_t entity_index{};
        Bounds2 bounds{};
        double winding{};
        std::vector<std::vector<Interval>> shared_per_segment;
    };

    std::vector<AreaRef> areas;
    for (std::size_t idx = 0; idx < entities.size(); ++idx) {
        const auto& entity = entities[idx];
        if (!is_closed_area_type(entity.type) || entity.segments.size() < 3 ||
            entity.stroke_segments.has_value())
            continue;
        try {
            const double area = signed_area_of_boundary(entity.segments);
            if (!std::isfinite(area) || std::abs(area) <= 1e-9) continue;
            const auto bounds = boundary_bounds(entity.segments);
            AreaRef ref;
            ref.entity_index = idx;
            ref.bounds = bounds;
            ref.winding = area > 0.0 ? 1.0 : -1.0;
            ref.shared_per_segment.resize(entity.segments.size());
            areas.push_back(std::move(ref));
        } catch (const std::exception&) {
            // Skip malformed area geometry without altering display.
        }
    }
    if (areas.size() < 2) return;

    for (std::size_t i = 0; i < areas.size(); ++i) {
        const auto& segs_a = entities[areas[i].entity_index].segments;
        for (std::size_t j = i + 1; j < areas.size(); ++j) {
            if (!bounds_overlap(areas[i].bounds, areas[j].bounds)) continue;
            const auto& segs_b = entities[areas[j].entity_index].segments;
            for (std::size_t sa = 0; sa < segs_a.size(); ++sa) {
                const bool a_straight = std::abs(segs_a[sa].sweep_radians) <= kStraightSweepEps;
                for (std::size_t sb = 0; sb < segs_b.size(); ++sb) {
                    const bool b_straight = std::abs(segs_b[sb].sweep_radians) <= kStraightSweepEps;
                    if (a_straight && b_straight) {
                        compare_straight_segments(segs_a[sa], areas[i].winding,
                                                  segs_b[sb], areas[j].winding,
                                                  areas[i].shared_per_segment[sa],
                                                  areas[j].shared_per_segment[sb]);
                    } else if (!a_straight && !b_straight) {
                        compare_arc_segments(segs_a[sa], areas[i].winding,
                                             segs_b[sb], areas[j].winding,
                                             areas[i].shared_per_segment[sa],
                                             areas[j].shared_per_segment[sb]);
                    }
                }
            }
        }
    }

    Boundary shared_separators;
    std::set<SeparatorKey> seen_separators;

    for (auto& area : areas) {
        auto& entity = entities[area.entity_index];
        if (explicit_override_ids.contains(entity.id.toStdString())) continue;
        bool has_any_shared = false;
        for (const auto& intervals : area.shared_per_segment) {
            if (!intervals.empty()) {
                has_any_shared = true;
                break;
            }
        }
        if (!has_any_shared) continue;

        Boundary exterior;
        Boundary shared;
        for (std::size_t k = 0; k < entity.segments.size(); ++k) {
            const auto& seg = entity.segments[k];
            const double full_len = segment_length(seg);
            if (area.shared_per_segment[k].empty()) {
                exterior.push_back(seg);
                continue;
            }
            const auto merged = merge_intervals(std::move(area.shared_per_segment[k]));
            double cursor = 0.0;
            for (const auto& span : merged) {
                if ((span.a - cursor) * full_len > kMinPieceLength) {
                    exterior.push_back(slice_segment(seg, cursor, span.a));
                }
                if ((span.b - span.a) * full_len > kMinPieceLength) {
                    const auto piece = slice_segment(seg, span.a, span.b);
                    shared.push_back(piece);
                    const auto key = canonical_separator_key(piece);
                    if (seen_separators.insert(key).second) {
                        shared_separators.push_back(piece);
                    }
                }
                cursor = std::max(cursor, span.b);
            }
            if ((1.0 - cursor) * full_len > kMinPieceLength) {
                exterior.push_back(slice_segment(seg, cursor, 1.0));
            }
        }
        if (!shared.empty()) {
            entity.stroke_segments = std::move(exterior);
            entity.hit_segments.insert(entity.hit_segments.end(), shared.begin(), shared.end());
        }
    }

    if (!shared_separators.empty()) {
        CanvasEntity separator;
        separator.id = QStringLiteral("__area_shared_separators__");
        separator.type = QStringLiteral("area_separator");
        separator.segments = std::move(shared_separators);
        separator.stroke_color = QColor(100, 116, 139);
        separator.dark_stroke_color = QColor(148, 163, 184);
        separator.output_stroke_width_mm = 0.16;
        separator.paper_stroke_width_on_screen = true;
        separator.filled = false;
        separator.selected = false;
        entities.push_back(std::move(separator));
    }
}

} // namespace sketch::desktop
