#pragma once

#include "sketch/geometry.hpp"
#include "sketch/annotation_catalog.hpp"
#include "sketch/performance_telemetry.hpp"
#include "sketch/reference_grid.hpp"

#include <QColor>
#include <QByteArray>
#include <QEvent>
#include <QFont>
#include <QHash>
#include <QImage>
#include <QMouseEvent>
#include <QPicture>
#include <QPainterPath>
#include <QPointer>
#include <QPolygonF>
#include <QRectF>
#include <QSharedPointer>
#include <QString>
#include <QStringList>
#include <QTransform>
#include <QWidget>

#include <functional>
#include <limits>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <optional>
#include <string>
#include <utility>
#include <vector>

class QPainter;
class QPaintDevice;
class QSvgRenderer;
class QTouchEvent;
class QPointingDevice;
class QMimeData;
class QContextMenuEvent;
class QLineEdit;
class QLabel;

namespace sketch::desktop {

enum class CanvasTool {
    select,
    boundary,
    wall,
    sloped_wall,
};

// Controls new picks only; retained scene content and selections stay intact.
enum class CanvasSelectionFilter { all, areas, objects, dimensions, labels, symbols, references };

// Retained vector artwork for one placed catalog symbol. The fallback boundary
// on CanvasEntity remains the authoritative hit-test, transform, minimap, and
// interchange geometry; this payload supplies the detailed screen/print/export
// presentation from the same physical footprint.
struct CanvasSvgSymbol {
    QString catalog_id;
    QByteArray document;
    // SHA-256 of document, computed when the retained scene is built so paint
    // never hashes every SVG on every frame.
    QByteArray artwork_sha256;
    QRectF view_box;
    QRectF footprint_view_box;
    Vec2 position{};
    double rotation_radians{};
    double width_metres{};
    double depth_metres{};
    bool flip_horizontal{};
    bool flip_vertical{};
    // Explicit instance paint intent; document and artwork_sha256 always refer
    // to the untouched source, shared by screen and output derivative rendering.
    std::optional<SymbolSvgPalette> svg_palette;
};

// Stable, screen-only edit point supplied by the document projection. Handles
// never participate in print/export geometry; the owning document remains the
// source of truth and receives exactly one commit after a completed drag.
struct CanvasVertexHandle {
    QString id;
    Vec2 position{};
    std::uint64_t source_revision{};
};

// Physical local axes for semantic objects whose retained strokes do not
// themselves preserve an instance's orientation. SVG symbols supply these
// values directly from their footprint. Positive dimensions are in metres.
struct CanvasSelectionFrame {
    Vec2 center{};
    double rotation_radians{};
    double width_metres{};
    double depth_metres{};
    // Optional authored angle for a projected model object. Its presented
    // angle may be shifted or reflected; snapping and readouts use the source.
    std::optional<double> source_rotation_radians;
    double source_rotation_direction{1.0};
};

// Nested roof children keep their owner identity and captured document revision.
struct CanvasRoofOpeningTarget {
    QString roof_id;
    QString opening_id;
    std::uint64_t source_revision{};
    bool operator==(const CanvasRoofOpeningTarget&) const = default;
};

// The reference axes are the presented roof's orthonormal horizontal axes,
// including any reflection, independent of the opening's physical facet angle.
// Width/depth are logical roof spans; multiplying by the corresponding surface
// scale gives the actual in-facet physical dimensions. Rotation therefore
// projects to a parallelogram rather than a generic orthogonal selection frame.
struct CanvasRoofOpeningFrame {
    Vec2 center{};
    Vec2 reference_along{1,0};
    Vec2 reference_across{0,1};
    double width_metres{};
    double depth_metres{};
    double rotation_radians{};
    double width_surface_scale{1.0};
    double depth_surface_scale{1.0};
};

struct CanvasRoofOpeningControls {
    CanvasRoofOpeningTarget target;
    CanvasRoofOpeningFrame frame;
    // Presented roof or roof_join ink owning this mouth. The typed target
    // retains the actual source roof identity; empty keeps legacy callers.
    QString presentation_owner_id;
};

struct CanvasRoofOpeningEdit {
    CanvasRoofOpeningTarget target;
    CanvasRoofOpeningFrame frame;
    // Signed resized axes; zero preserves the axis. The opposite side/corner
    // stays anchored when the destination facet changes its projected basis.
    Vec2 resize_axes{};
};

// One complete typed child cohort; the host manufactures every member from
// this common displayed-plan transform and commits it atomically.
struct CanvasRoofOpeningGroupEdit {
    std::vector<CanvasRoofOpeningTarget> targets;
    Vec2 pivot{};
    Vec2 translation{};
    double rotation_radians{};
    double uniform_scale{1.0};
    // Directional parametric resizing about the captured common pivot. Member
    // centres stretch along these axes; manufacture retains physical rectangles.
    Vec2 axis_scale{1.0,1.0};
    double axis_rotation_radians{};
};

// Semantic, screen-only opening controls. The jamb points lie on the host
// baseline; width editing pins the opposite jamb and never scales the artwork.
struct CanvasOpeningWidthControls {
    Vec2 start_jamb{};
    Vec2 end_jamb{};
    double width_metres{};
    double height_metres{};
    std::uint64_t source_revision{};
    // Exact analytical host and distance from its start to the start jamb.
    // Omitted by legacy callers that supply straight jamb controls only.
    std::optional<Segment> host_baseline;
    double offset_metres{};
};

// Two semantic wall-hosted spans belonging to one corner-window owner. The
// shared corner is fixed; at_start identifies that corner on each host.
struct CanvasCornerWindowWidthControls {
    std::array<CanvasOpeningWidthControls, 2> legs{};
    std::array<bool, 2> at_start{};
};

// Absolute semantic station for one opening body move along its captured host.
// The host consumes this during the ordinary exact move-preview callback.
struct CanvasOpeningMoveIntent {
    QString entity_id;
    double offset_metres{};
    std::uint64_t source_revision{};
};

struct CanvasEntity {
    QString id;
    QString type;
    Boundary segments;
    double thickness_metres{0.08};
    bool selected{false};
    // Optional section/material presentation. These values are deliberately
    // retained on the canvas value rather than inferred from pixels so screen,
    // print, and export rendering share the same persisted view settings.
    bool filled{false};
    QString hatch_pattern{QStringLiteral("none")};
    double hatch_scale{1.0};
    QColor fill_color{};
    // Optional presentation overrides from semantic annotation/style records.
    // An invalid color or non-positive width keeps the canvas default.
    QColor stroke_color{};
    // Semantic defaults may provide a second high-contrast screen color for
    // dark canvases. User-authored overrides intentionally leave this unset.
    QColor dark_stroke_color{};
    double stroke_width_metres{};
    // Fixed paper-space line weight for fitted or explicitly scaled output.
    // Zero keeps the normal model-space or cosmetic canvas default.
    double output_stroke_width_mm{};
    bool dimension_end_ticks{false};
    std::optional<CanvasSvgSymbol> svg_symbol;
    std::vector<CanvasVertexHandle> vertex_handles;
    // Closed semantic voids retained with the outer boundary. They share the
    // entity transform and stroke, while OddEvenFill keeps their interiors
    // clear in the interactive canvas and in print/export output.
    std::vector<Boundary> holes;
    std::optional<CanvasSelectionFrame> resize_frame;
    std::optional<CanvasOpeningWidthControls> opening_width_controls;
    // Opt-in area styling uses the explicit paper width in screen pixels too.
    // Appended to retain existing aggregate initialization order.
    bool paper_stroke_width_on_screen{false};
    // Analytical source points used by the interactive wall snap resolver.
    // Wall footprints are offsets from their baselines, so their centerline
    // endpoints must be retained separately from the painted outline.
    std::vector<Vec2> snap_points;
    Boundary snap_segments;
    // Complete segments retain physical fill and picking geometry. Joined
    // walls omit only their internal corner seams from this derived stroke
    // path, shared by interactive painting and fitted print/export output.
    std::optional<Boundary> stroke_segments;
    // Interaction-only geometry, such as the analytical span through an open
    // casement. It remains pickable without painting a false closed pane.
    Boundary hit_segments;
    // Derived comparison presentation only; historical geometry stays exact.
    bool dashed_stroke{false};
    // Analytical baselines for directional alignment of visible walls,
    // independent of the active floor's ordinary mouse snap candidates.
    Boundary drawing_alignment_segments;
    // Explicit persisted styles; absence preserves legacy screen/output alpha.
    std::optional<double> fill_opacity;
    QString line_pattern{QStringLiteral("solid")};
    // Derived profile identity within one semantic edit target. Empty retains
    // legacy single-presentation matching; picking and callbacks use id.
    QString presentation_key;
    // Physical model-plan annotations are projected with their source axes.
    // Legacy symbols retain saved view-overlay XY when false.
    bool model_plan{false};
    // Complete analytical wall baseline for endpoint length editing. Unlike
    // snap_segments, this is not clipped and never contributes snap targets.
    // The visible vertex handles still determine which endpoints can be edited.
    std::optional<Segment> endpoint_baseline;
    // Read-only comparison previews retain semantic ink (for example red
    // demolition marks) while the normal selection frame indicates focus.
    bool preserve_selected_stroke{false};
    // Screen-only controls, appended to preserve aggregate initialization.
    std::optional<CanvasCornerWindowWidthControls> corner_window_width_controls;
};

// A geometry presentation is distinct from its semantic model owner. Embedded
// profiles may share an ID with a persisted body, so source-frame admission
// also retains the exact profile key and the captured geometry type.
struct CanvasEntityPresentationIdentity {
    QString id;
    QString presentation_key;
    QString type;
    bool operator==(const CanvasEntityPresentationIdentity&) const = default;
};

// Derived labels may share their owner ID while presenting distinct roles.
struct CanvasLabelPresentationIdentity {
    QString id;
    QString callout_role;
    QString selection_type;
    bool operator==(const CanvasLabelPresentationIdentity&) const = default;
};

// A retained document annotation. Unlike BoundaryDraftPreview, labels are
// part of the committed drawing and therefore render in both screen and
// fit-to-content output.
struct CanvasLinearLabelPlacement {
    Segment anchor;
    Vec2 outward_normal{};
    double clearance_metres{};
};

struct CanvasLabel {
    QString id;
    Vec2 position{};
    QString text;
    bool selected{false};
    double rotation_radians{};
    double scale{1.0};
    double text_height_metres{0.15};
    // Positive finite values specify a fixed paper font size in millimetres;
    // zero retains legacy model-height sizing. Paper size ignores model zoom
    // and instance scale, using the fitted sheet scale when supplied,
    // otherwise output-device DPI or interactive widget DPI.
    double paper_height_mm{};
    QColor color{}; // Invalid retains the canvas/output theme color.
    bool bold{};
    bool italic{};
    // Optional semantic annotation fill. `none` keeps the normal readable
    // canvas label background while other patterns are rendered consistently
    // in interactive and fitted/output scenes.
    QColor fill_color{};
    QString fill_pattern{QStringLiteral("none")};
    // Dimension callouts use a compact surface for legibility. Plan labels
    // and floor titles render directly on the drawing like conventional
    // architectural annotations.
    bool show_background{true};
    // Automatically derived room/area labels may shift within their owning
    // boundary to avoid covering placed furniture and fixtures.
    bool avoid_components{false};
    // Room names and floor titles belong to plan views. Explicit annotation
    // labels remain available to elevation/section presentation.
    bool plan_only{false};
    // Label-only semantic entities (for example an area dimension) have no
    // line CanvasEntity from which category picking could infer their type.
    QString selection_type;
    // Derived wall measurements only. Authored annotations keep their anchor.
    std::optional<CanvasLinearLabelPlacement> automatic_linear_placement;
    // Derived area presentation; both positions are model-space metres.
    std::optional<Vec2> leader_start;
    std::optional<Vec2> plan_label_offset;
    // Empty or generic sans-serif retains the bundled workspace font.
    QString font_family;
    // Authored model-space plan anchor; unlike derived plan_only labels,
    // these remain selectable and have normal annotation transform handles.
    bool model_plan{false};
    // Generated wall/area text with an explicit model angle keeps that authored
    // baseline through named-plan projection. Automatic text stays upright.
    bool derived_label_manual_rotation{false};
    // Horizontal text anchor in the label's local axes. Center preserves
    // historical labels; left/right put the corresponding text edge at position.
    QString text_alignment{QStringLiteral("center")};
    // Distinguishes derived presentations sharing one native owner identity.
    // Selection and viewport membership continue to use id.
    QString callout_role;
    std::optional<double> fill_opacity;
};

// Padded local pixel bounds before rotation, using only captured rendering
// values. A worker may supply its own QImage paint device without a widget.
// Invalid scale, DPI, or an absent device yields an empty rectangle.
[[nodiscard]] QRectF canvasLabelLayoutBounds(const CanvasLabel& label, QFont font,
    const QPaintDevice* device, double pixels_per_metre, double dpi_y);

// Exact geometric totals from the candidate document, used only while editing.
struct CanvasBoundaryPreviewMetrics {
    double area_square_metres{};
    double perimeter_metres{};
    // An open physical axis uses its admitted length instead of area totals.
    std::optional<double> length_metres;
};

// A raster underlay is a retained presentation value sourced from a
// Document Asset. Source pixels never become measurement truth; the explicit
// metres-per-source-unit calibration controls its model-space footprint.
struct CanvasReference {
    QString id;
    QImage image;
    Vec2 position{};
    double metres_per_source_unit{0.01};
    double scale{1.0};
    double rotation_degrees{};
    bool flip_horizontal{};
    bool flip_vertical{};
    double intensity{1.0};
    bool visible{true};
    bool selected{false};
};

struct CanvasReferenceGrid {
    QString id;
    std::vector<ReferenceGridLine> lines;
    bool visible{true};
    // Axis labels are retained with the rendered grid so screen, print, and
    // export output share the same presentation metadata.
    QString x_label;
    QString y_label;
};

struct BoundaryDraftLabel {
    Vec2 position{};
    QString text;
    double rotation_radians{};
};

// Captured by the host at key-down and re-admitted at key-up. Canvas gestures
// never manufacture document authority or infer which pending edge to omit.
struct CanvasPendingDimensionTarget {
    std::string identity_namespace;
    std::string boundary_id;
    std::string segment_id;
    std::uint64_t revision{};
    std::uint64_t semantic_serial{};
    bool operator==(const CanvasPendingDimensionTarget&) const = default;
};

// A document-independent rendering value for an unfinished boundary. The
// canvas owns only a copy; the authoring session remains the source of truth.
struct BoundaryDraftPreview {
    Boundary segments;
    std::vector<BoundaryDraftLabel> labels;
    std::optional<Vec2> anchor;
    std::optional<Vec2> pen_position;
    std::optional<Segment> rubber_band;
    QString instruction;
    // Authoring owns phase/pen state; dimension placement must never close.
    bool can_close_on_anchor{false};
    // Only a mouse-authored next segment uses the relative length magnet.
    // Anchor/dimension placement and precise typed construction stay exact.
    bool length_snap_active{false};
};

// Model-space geometry for a pending physical wall segment. The canvas uses
// the actual thickness to show the footprint and its current length while the
// document remains untouched until the click is committed.
struct WallDraftPreview {
    Vec2 start{};
    Vec2 end{};
    double thickness_metres{0.14};
    QString dimension_text;
    double sweep_radians{0.0};
};

// Model-authorized alignment choices for the active drawing session. These
// guides are screen-only; the host owns selection, validation and acceptance.
struct DrawingWitness {
    Segment segment;
    bool horizontal{};
    bool selected{};
    QString dimension_text;
    QString command_text;
};

inline constexpr double sketch_content_padding_mm = 2.0;

// Vector commands in a stable, drawing-local coordinate system. ink_bounds
// comes from explicit painted-primitive measurements, not QPicture's own
// bounds or model anchors. Replay on
// a device with the picture's logical DPI to preserve paper fonts and strokes.
struct CanvasSketchContentRecording {
    QPicture picture;
    QRectF ink_bounds;
    Vec2 model_center{};
    double model_scale{};
    double pixels_per_mm{};
};

// Opaque value captured from the canvas's CURRENT exact-preview proposal (see
// PlanCanvas::*PreviewDisplayState). It names one lane, one gesture, one serial
// and the paint intent of that proposal. A host stores it with its pending work
// and later passes it back to the matching PlanCanvas::display*Preview. Hosts
// never interpret or construct its contents. An invalid state is inert.
class CanvasPreviewDisplayState {
public:
    [[nodiscard]] bool valid() const noexcept { return m_lane != Lane::none && !m_canvas.isNull(); }
    // The proposal serial this state was captured from (diagnostics only).
    [[nodiscard]] std::uint64_t serial() const noexcept { return m_serial; }

private:
    friend class PlanCanvas;
    enum class Lane : unsigned char { none, move, transform, boundary_vertex, opening_width };
    QPointer<const QWidget> m_canvas;
    Lane m_lane{Lane::none};
    std::uint64_t m_gesture{};
    std::uint64_t m_serial{};
    // Move: translation and relative rotation. Transform: uniform scale and
    // rotation, axis scales. Vertex: target. Opening width: scale.
    Vec2 m_delta{};
    double m_rotation{};
    double m_scale{1.0};
    double m_axis_x{1.0};
    double m_axis_y{1.0};
};

class PlanCanvas final : public QWidget {
public:
    explicit PlanCanvas(QWidget* parent = nullptr);

    void setPerformanceMeasured(std::function<void(PerformanceMetric,
                                std::chrono::steady_clock::duration)> callback);
    void beginPerformanceMeasurement(PerformanceMetric metric,
        std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now());
    void cancelPerformanceMeasurement(PerformanceMetric metric);
    void resetPerformanceMeasurements();

    void setEntities(std::vector<CanvasEntity> entities);
    [[nodiscard]] const std::vector<CanvasEntity>& entities() const noexcept { return m_entities; }
    // Screen-only projection of another floor. Source world geometry stays
    // exact; offset is applied by the renderer. Ghosts never enter document
    // bounds, picking, snapping, composition guides, or public output.
    void setFloorGhost(std::vector<CanvasEntity> entities, double opacity,
                       Vec2 offset_metres, std::vector<CanvasLabel> labels = {});
    void clearFloorGhost();
    [[nodiscard]] const std::vector<CanvasEntity>& floorGhostEntities() const noexcept {
        return m_floor_ghost_entities;
    }
    [[nodiscard]] const std::vector<CanvasLabel>& floorGhostLabels() const noexcept {
        return m_floor_ghost_labels;
    }
    [[nodiscard]] double floorGhostOpacity() const noexcept { return m_floor_ghost_opacity; }
    [[nodiscard]] Vec2 floorGhostOffset() const noexcept { return m_floor_ghost_offset; }
    void setTool(CanvasTool tool);
    void setSelectionFilter(CanvasSelectionFilter filter);
    [[nodiscard]] CanvasSelectionFilter selectionFilter() const noexcept { return m_selection_filter; }
    void setGridEnabled(bool enabled);
    void setSnapEnabled(bool enabled);
    // Rotation / placement angle snap step (Preferences); Shift stays free.
    // Non-finite or non-positive values are ignored. Default 45 degrees.
    void setAngleSnapDegrees(double degrees);
    [[nodiscard]] double angleSnapDegrees() const noexcept { return m_angle_snap_degrees; }
    [[nodiscard]] double angleSnapRadians() const noexcept { return m_angle_snap_degrees * std::numbers::pi / 180.0; }
    void setWallSnapEnabled(bool enabled);
    void setOrthoEnabled(bool enabled) {
        if (m_ortho_enabled == enabled) return;
        m_ortho_enabled = enabled;
        update();
    }
    [[nodiscard]] bool orthoEnabled() const noexcept { return m_ortho_enabled; }
    void setPlainLeftDragMarquee(bool enabled) { m_plain_left_drag_marquee = enabled; }
    [[nodiscard]] bool plainLeftDragMarquee() const noexcept { return m_plain_left_drag_marquee; }
    // Hides the snap glyph and its name until the pointer next moves. Call
    // after a point is committed or a project opens.
    void clearSnapCue();
    [[nodiscard]] bool snapCueCleared() const noexcept { return m_snap_cue_cleared; }
    // Tools that project onto a host consume raw coordinates, independently
    // of the user's retained grid/geometry snapping preference.
    void setRawPointInput(bool enabled);
    void setOverviewMapEnabled(bool enabled);
    [[nodiscard]] bool overviewMapEnabled() const noexcept { return m_overview_map_enabled; }
    void setMetricUnits(bool metric);
    // Updates the interactive canvas surface without changing the model or
    // any explicit output background passed to renderScene(...).
    void setCanvasBackground(QColor background);
    void setSelectedId(const QString& entity_id);
    // Publish explicit ordinary IDs separately from typed roof-opening targets.
    // Invisible ordinary members still prevent partial child transform controls.
    void setSelectedIds(const QStringList& entity_ids);
    // Transient generated callout roles are independent of their owner bodies.
    void setSelectedGeneratedLabelPresentations(std::vector<CanvasLabelPresentationIdentity> identities);
    [[nodiscard]] std::vector<CanvasLabelPresentationIdentity> selectedGeneratedLabelPresentations() const;
    // Includes ordinary labels/references and geometry; independently selected
    // generated roles never contribute owner IDs. Valid until a scene/selection update.
    [[nodiscard]] const QStringList& selectedIds() const;
    [[nodiscard]] std::vector<CanvasEntityPresentationIdentity> selectedEntityPresentations() const;
    [[nodiscard]] std::vector<CanvasLabelPresentationIdentity> selectedLabelPresentations() const;
    // Screen-only retained selection caption. It is painted inside the canvas
    // and is intentionally excluded from print/export rendering.
    void setSelectionCaption(QString caption);
    void setSelectionTransformEnabled(bool resize_enabled, bool rotate_enabled);
    void setSelectionAxisResizeEnabled(bool enabled);
    // Prompt painted on an empty drawing when no tool or draft is active.
    void setEmptyDrawingHint(QString hint);
    [[nodiscard]] QString emptyDrawingHint() const { return m_empty_drawing_hint; }
    // True when the hint is currently painted (empty drawing, idle canvas).
    [[nodiscard]] bool emptyDrawingHintVisible() const;
    // Explicit independent-root/selected-child side resize. IDs remain ordinary
    // owners only; typed children come from the actual canvas selection.
    // The host supplies analytical axes;
    // ordinary multi-selection and corner transforms retain their own opt-ins.
    void setSelectionAxisResizeCohort(QStringList ids, std::optional<CanvasSelectionFrame> frame);
    [[nodiscard]] std::optional<CanvasSelectionFrame> selectionAxisResizeCohortFrame() const;
    void setLabels(std::vector<CanvasLabel> labels);
    [[nodiscard]] const std::vector<CanvasLabel>& labels() const noexcept { return m_labels; }
    void setReference(std::optional<CanvasReference> reference);
    void setReferences(std::vector<CanvasReference> references);
    [[nodiscard]] const std::vector<CanvasReference>& references() const noexcept { return m_references; }
    [[nodiscard]] std::optional<CanvasReference> reference() const {
        return m_references.empty() ? std::nullopt : std::optional{m_references.front()};
    }
    void setReferenceGrids(std::vector<CanvasReferenceGrid> grids);
    [[nodiscard]] const std::vector<CanvasReferenceGrid>& referenceGrids() const noexcept {
        return m_reference_grids;
    }
    void setBoundaryPreview(std::vector<Vec2> points);
    void setWallPreview(std::optional<WallDraftPreview> wall);
    // Compatibility for existing smoke fixtures and callers that only need
    // the former baseline-only rubber band.
    void setWallPreview(std::pair<Vec2, Vec2> wall) {
        setWallPreview(WallDraftPreview{wall.first, wall.second, 0.14, {}});
    }
    [[nodiscard]] const std::optional<WallDraftPreview>& wallPreview() const noexcept {
        return m_wall_preview;
    }
    void setDrawingWitnesses(std::vector<DrawingWitness> witnesses);
    [[nodiscard]] const std::vector<DrawingWitness>& drawingWitnesses() const noexcept {
        return m_drawing_witnesses;
    }
    void setBoundaryDraftPreview(std::optional<BoundaryDraftPreview> preview);
    [[nodiscard]] const std::optional<BoundaryDraftPreview>& boundaryDraftPreview() const noexcept {
        return m_boundary_draft_preview;
    }
    // A pending library component is never part of committed geometry,
    // selection, snapping, content bounds, minimap, print or export.
    void setComponentPlacementPreview(std::optional<CanvasEntity> preview);
    [[nodiscard]] const std::optional<CanvasEntity>& componentPlacementPreview() const noexcept {
        return m_component_placement_preview;
    }
    void setComponentPlacementGroupPreview(std::vector<CanvasEntity> entities,
        std::vector<CanvasLabel> labels = {}, std::optional<Bounds2> crop = std::nullopt);
    void clearComponentPlacementPreview();
    // Hover workers publish on the UI thread against one pointer proposal.
    // Leave, cancellation, navigation and scene replacement retire its serial.
    [[nodiscard]] std::uint64_t beginComponentPlacementPreview();
    [[nodiscard]] std::uint64_t componentPlacementPreviewSerial() const noexcept {
        return m_component_placement_preview_serial;
    }
    [[nodiscard]] bool componentPlacementPreviewPending() const noexcept {
        return m_component_placement_preview_pending;
    }
    bool completeComponentPlacementPreview(std::uint64_t serial,
        std::optional<CanvasEntity> preview);
    bool completeComponentPlacementGroupPreview(std::uint64_t serial,
        std::vector<CanvasEntity> entities, std::vector<CanvasLabel> labels = {},
        std::optional<Bounds2> crop = std::nullopt);
    void clearPreview();
    void fitView();
    void zoomBy(double factor);
    void zoomBy(double factor, QPointF anchor);
    // Synchronize read-only drawing views in model coordinates. Invalid
    // transforms are ignored; valid scales use the interactive zoom limits.
    void setViewTransform(Vec2 center, double scale);
    void setNavigationChanged(std::function<void(Vec2, double)> callback);
    // Compact in-canvas navigation aid. The map is screen-only and never
    // participates in printable/exported scene output.
    [[nodiscard]] QRectF overviewMapRect() const noexcept;
    [[nodiscard]] Vec2 viewCenter() const noexcept { return m_view_center; }
    [[nodiscard]] double viewScale() const noexcept { return m_scale; }
    // Monotonic input authority: restoring the same camera values does not
    // revive an edit captured before navigation or a display change.
    [[nodiscard]] std::uint64_t navigationGeneration() const noexcept { return m_navigation_generation; }
    // Current screen grid increment, shared by painting and interactive snap.
    [[nodiscard]] double gridSpacingMetres() const noexcept;
    [[nodiscard]] double drawingLengthIncrementMetres() const noexcept;
    // Hosted placement uses a distance along its wall, independently of raw
    // XY input. Snap off or Shift disables its practical length increment.
    [[nodiscard]] double placementLengthIncrementMetres() const noexcept;
    // Read-only length labels share practical inch fractions or metric units.
    // An approximation marker distinguishes rounded display from exact geometry.
    [[nodiscard]] static QString drawingLengthText(double metres, bool metric);
    // Public scene renderers use committed content, excluding selection,
    // cursor feedback and transient edits even at the current viewport scale.
    void renderScene(QPainter& painter, const QRectF& viewport) const;
    void renderScene(QPainter& painter, const QRectF& viewport, bool fit_to_content,
                     QColor background) const;
    // Renders a committed scene at an explicit model-to-device scale and
    // center. This is used by persisted sheet viewports so paper scale is
    // independent from the interactive canvas zoom. A finite positive paper
    // pixels/mm override sizes paper labels to the fitted sheet; absent or
    // invalid overrides retain output-device DPI sizing.
    void renderSceneAt(QPainter& painter, const QRectF& viewport, double scale,
                       Vec2 view_center, QColor background,
                       std::optional<double> paper_pixels_per_mm = std::nullopt) const;
    // Separate tight-output contract: committed vectors/labels only, with no
    // canvas surface, references, grids or interaction overlays. The fixed
    // default scale is presentation sizing, independent of interactive zoom.
    [[nodiscard]] std::optional<CanvasSketchContentRecording> recordSketchContent(
        double model_scale = 80.0, QString* diagnostic = nullptr) const;
    void setSketchCompositionGuideEnabled(bool enabled);
    [[nodiscard]] bool sketchCompositionGuideEnabled() const noexcept {
        return m_sketch_composition_guide_enabled;
    }
    [[nodiscard]] std::optional<QRectF> sketchCompositionGuideRect() const;
    [[nodiscard]] Vec2 contentCenter() const noexcept;
    // Interactive selection frame in widget-local logical pixels, including
    // its fixed screen padding. Empty when no drawable selection is retained.
    // Re-query after selection, pan, zoom, or resize to anchor contextual UI.
    [[nodiscard]] std::optional<QRectF> selectionBounds() const;
    // Padded local pixel bounds at the supplied model scale, before rotation.
    // Use this for derived label placement so anchors match canvas painting.
    [[nodiscard]] QRectF labelLayoutBounds(const CanvasLabel& label,
                                          double pixels_per_metre) const;
    // Actual painted control, including rotation and annotation avoidance.
    [[nodiscard]] std::optional<QPointF> selectionRotationHandlePosition() const;
    // Painted side (single-axis resize) handle centres in widget coordinates;
    // empty when the selection offers corner handles only.
    [[nodiscard]] std::vector<QPointF> selectionAxisHandlePositions() const;
    void setSelectionControlsVisible(bool visible) {
        if (!visible && (m_generated_label_move_identity || !m_roof_opening_group_capture.empty() ||
            !m_mixed_selection_capture.empty())) resetGesture();
        m_selection_controls_visible = visible;
        update();
    }

    void setPointClicked(std::function<void(Vec2)> callback);
    // A temporary one-click command consumes input before picks or authoring.
    // Opt into the cursor's effective grid/object/fine-input coordinate so a
    // preview and its click share exactly one placement. Legacy callers keep
    // their raw painted-point semantics.
    void setPointPlacementRequested(std::function<void(Vec2)> callback,
        bool use_effective_input = false);
    void setEntityClicked(std::function<void(QString)> callback);
    // Unmodified left-button double-click with idle selection available. The
    // first click already applied ordinary selection; this requests the object's
    // contextual editor without replaying a second selection/authoring press.
    void setEntityDoubleClicked(std::function<void(QString)> callback);
    // Returning true consumes the contextual request; false uses the body editor.
    void setLabelDoubleClicked(std::function<bool(CanvasLabelPresentationIdentity)> callback);
    void setGeneratedLabelSelectionClicked(std::function<void(CanvasLabelPresentationIdentity, bool additive)> callback);
    // Generated room/area callouts retain their exact presentation selection.
    // Admission occurs after drag slop; coordinates are the painted label's
    // absolute anchor in the currently presented model/scene XY.
    void setGeneratedLabelMoveStarted(std::function<bool(CanvasLabelPresentationIdentity)> callback);
    // false previews; true finishes after canvas gesture state is retired.
    void setGeneratedLabelMoved(std::function<void(CanvasLabelPresentationIdentity, Vec2, bool)> callback);
    // Retires an admitted capture once on cancellation or callback failure.
    void setGeneratedLabelMoveCanceled(std::function<void()> callback);
    [[nodiscard]] std::optional<CanvasLabelPresentationIdentity> labelPresentationAt(QPointF point) const;
    [[nodiscard]] std::optional<CanvasLabelPresentationIdentity> labelPresentationAtModelPoint(Vec2 point) const {
        return labelPresentationAt(toScreen(point,QRectF(rect())));
    }
    [[nodiscard]] std::optional<CanvasLabel> labelPresentation(const CanvasLabelPresentationIdentity& identity) const;
    // Widget-coordinate bounding box of one painted label (rotation included).
    [[nodiscard]] std::optional<QRectF> labelScreenBounds(const CanvasLabelPresentationIdentity& identity) const;

    // Inline length editing (DimensionLabel "editing" state). Double-clicking
    // a length label, or Enter while one is selected, replaces its text with
    // a canvas field. The host owns applicability and the document command:
    // `resolve` returns the prefilled input text for an editable length label
    // (nullopt: not a length; the ordinary double-click contract applies);
    // `commit` applies the typed text and returns an empty string on success
    // or a short fact+fix message, which keeps the field open in its error
    // state. Esc and focus loss cancel without any document change.
    void setInlineLengthEditRequested(
        std::function<std::optional<QString>(CanvasLabelPresentationIdentity)> resolve,
        std::function<QString(CanvasLabelPresentationIdentity, QString)> commit);
    bool beginInlineLengthEdit(const CanvasLabelPresentationIdentity& identity);
    // Opens the editor on the single selected length label, if any.
    bool beginInlineLengthEditForSelection();
    bool acceptInlineLengthEdit();
    void cancelInlineLengthEdit();
    [[nodiscard]] bool inlineLengthEditActive() const noexcept { return m_inline_length_target.has_value(); }
    [[nodiscard]] std::optional<CanvasLabelPresentationIdentity> inlineLengthEditTarget() const {
        return m_inline_length_target;
    }
    [[nodiscard]] QLineEdit* inlineLengthEditor() const noexcept { return m_inline_length_editor; }
    [[nodiscard]] QString inlineLengthEditError() const;
    void setEntitySelectionClicked(std::function<void(QString, bool)> callback);
    // Alt-click supplies distinct overlapping targets, with the ordinary pick
    // first. Starting captures source authority; completion resolves the pick.
    // The shell owns cycling and admission; a drag still navigates.
    void setOverlapSelectionRequested(std::function<bool(bool, QStringList)> callback);
    // Typed Alt overlap preserves every actual child mouth under the pointer.
    // Starting receives empty hits; shell admission owns all selection changes.
    void setSemanticOverlapSelectionRequested(
        std::function<bool(bool, QStringList, std::vector<CanvasRoofOpeningTarget>)> callback);
    // Ctrl-drag rectangle selection adds to the retained selection.
    void setEntitiesSelected(std::function<void(QStringList, bool)> callback);
    // Edit > Select all: every selectable presentation in this plan, using the
    // Ctrl marquee's enclosure rules and the active selection filter as if one
    // marquee surrounded the whole drawing. Empty while selection is disabled.
    [[nodiscard]] QStringList selectableIds() const;
    // Commits one model-space move after the interactive preview ends. A hosted
    // opening's delta is its constrained midpoint displacement; the host keeps
    // the exact semantic command captured by the move-preview provider.
    // Returning false rejects the preview without leaving canvas-only geometry.
    // The legacy provider receives translation only. The three-argument
    // provider opts into a combined translation/relative view rotation edit.
    void setEntitiesMoveRequested(std::function<bool(QStringList, Vec2)> callback);
    void setEntitiesMoveRequested(std::function<bool(QStringList, Vec2, double)> callback);
    // Read/copy during the exact preview callback; reset/cancel clears this.
    // Rotation is relative to the source in displayed-plan coordinates.
    [[nodiscard]] double entitiesMovePreviewRotationRadians() const noexcept {
        return m_move_preview_rotation_radians;
    }
    // Capture document authority when a selected frame takes the press.
    void setEntitiesMoveStarted(std::function<void(QStringList)> callback);
    void setEntitiesMoveRejected(std::function<void(QStringList, Vec2)> callback);
    // Optional exact proposal for a group move. A configured provider owns
    // admission, including unavailable results. The host may mark this serial
    // pending and complete it asynchronously.
    void setEntitiesMovePreviewRequested(std::function<std::optional<std::vector<CanvasEntity>>(
        QStringList, Vec2, std::uint64_t)> callback);
    [[nodiscard]] std::uint64_t entitiesMovePreviewSerial() const noexcept { return m_move_preview_serial; }
    [[nodiscard]] bool entitiesMovePreviewPending() const noexcept { return m_move_preview_pending || m_move_release_pending; }
    // The scheduler can cancel superseded work once the pointer is released.
    [[nodiscard]] bool previewReleasePending() const noexcept {
        return m_move_release_pending || m_transform_release_pending || m_vertex_release_pending ||
            m_roof_opening_release_pending || m_roof_opening_group_release_pending;
    }
    [[nodiscard]] std::vector<CanvasEntity> entitiesMovePreview() const { return m_move_entities_preview; }
    // Read/copy during the move-preview callback. Reset/release clears this;
    // the host retains the admitted command for the eventual move commit.
    [[nodiscard]] std::optional<CanvasOpeningMoveIntent> openingMovePreviewIntent() const {
        return m_opening_move_preview_intent;
    }
    bool markEntitiesMovePreviewPending(std::uint64_t serial);
    bool completeEntitiesMovePreview(std::uint64_t serial,
        std::optional<std::vector<CanvasEntity>> result, std::vector<CanvasLabel> labels = {}, std::vector<CanvasReference> references = {},
        std::optional<std::vector<CanvasRoofOpeningControls>> child_controls = std::nullopt);
    // Display-only protocol (all four lanes: move, transform, vertex, opening
    // width). Capture the state from the CURRENT proposal inside its preview
    // callback (or while it is pending) and keep it with the host's work. If a
    // newer proposal has since superseded that serial, a verified successful
    // result of the older work may still be shown through the matching display
    // method. It repaints dependent bodies from the older result and moves the
    // selected bodies/frames by the residual from the older intent to the
    // current pointer. It is paint-only: it never changes the current serial,
    // pending/valid/release state, never calls a host callback and never
    // authorizes a finish/commit; the current serial still ends only through the
    // complete* methods. Returns false, changing nothing, unless the state is
    // valid, belongs to this lane and still-active gesture, its serial is
    // newer than any displayed result and older than the current serial, and
    // the current request is still pending; or the result fails the same
    // identity/geometry validation as complete*. Cancellation, focus loss, scene
    // replacement, an invalid current result and gesture end reject all states.
    [[nodiscard]] CanvasPreviewDisplayState entitiesMovePreviewDisplayState() const;
    bool displayEntitiesMovePreview(const CanvasPreviewDisplayState& state,
        std::vector<CanvasEntity> result, std::vector<CanvasLabel> labels = {},
        std::vector<CanvasReference> references = {},
        std::optional<std::vector<CanvasRoofOpeningControls>> child_controls = std::nullopt);
    // Commits a single-selection transform after the interactive preview.
    // Scale is relative and uniform; rotation is a relative radian delta.
    void setEntityTransformRequested(std::function<bool(QString, double, double)> callback);
    void setEntityTransformStarted(std::function<void(QString)> callback);
    // Physical wall groups use only host-admitted exact transform proposals.
    // The host admits rotation and uniform scaling separately; there is no
    // affine geometry fallback or canvas-owned document mutation.
    void setWallGroupRotationEnabled(bool enabled);
    void setWallGroupScaleEnabled(bool enabled);
    // Opt-in rigid ordinary/typed-child cohorts. Exact completion must include
    // every child mouth with its original captured target and presentation owner.
    // This capability never enables uniform or directional resizing.
    void setMixedSelectionRigidTransformEnabled(bool enabled);
    // Separate opt-in uniform corner resize for complete ordinary/typed-child
    // cohorts. The opposite actual frame corner is captured before start;
    // exact completion must include every captured child mouth. No side resize.
    void setMixedSelectionScaleEnabled(bool enabled);
    // Immutable canvas-world pivot is available before the start callback;
    // outside a gesture this is the eligible retained group's frame center.
    [[nodiscard]] std::optional<Vec2> wallGroupRotationPivot() const;
    void setEntitiesTransformStarted(std::function<void(QStringList)> callback);
    // Relative uniform scale, canvas-world radians and the captured pivot.
    // Rotation sends scale 1; corner scaling sends radians 0. Mark/complete
    // use the shared transform serial. Unmarked nullopt/empty rejects the group.
    void setEntitiesTransformPreviewRequested(std::function<std::optional<std::vector<CanvasEntity>>(
        QStringList, double, double, Vec2, std::uint64_t)> callback);
    void setEntitiesTransformRequested(std::function<bool(QStringList, double, double, Vec2)> callback);
    // Capture authority at an opening-width or boundary-vertex press.
    void setEntityEditGestureStarted(std::function<void(QString)> callback);
    // Admit semantic input against the exact displayed source before any hit
    // or handle work. Context cancellation remains a shell-owned decision.
    void setInteractionAdmissionRequested(std::function<bool(bool context)> callback);
    // Wall and Sloped Wall share idle selection with the ordinary pointer.
    // The host supplies pending authoring state even if its preview is absent.
    // This read-only predicate must not refresh or mutate the canvas.
    void setIdleWallSelectionRequested(std::function<bool()> callback);
    // True while the host's Draw choice traces existing geometry (Area or
    // Measured lines). Then a stationary click that snaps to a wall endpoint,
    // wall corner or area vertex places a node instead of selecting the hit.
    // Retained selections still take the deselect-only first click.
    void setVertexStartsDrawingRequested(std::function<bool()> callback);
    // nullopt retains the ordinary transform preview; an engaged empty
    // proposal rejects it. Pending exact projections never invent geometry.
    void setEntityTransformPreviewRequested(std::function<std::optional<std::vector<CanvasEntity>>(
        QString, double, double, Vec2, std::uint64_t)> callback);
    [[nodiscard]] std::uint64_t entityTransformPreviewSerial() const noexcept { return m_transform_preview_serial; }
    [[nodiscard]] bool entityTransformPreviewPending() const noexcept { return m_transform_preview_pending || m_transform_release_pending; }
    [[nodiscard]] std::vector<CanvasEntity> entityTransformPreview() const { return m_transform_entities_preview; }
    bool markEntityTransformPreviewPending(std::uint64_t serial);
    // Cohort side resize always uses marked exact completion with a finite,
    // positive analytical cohort_frame. Missing frames reject the proposal.
    bool completeEntityTransformPreview(std::uint64_t serial,
        std::optional<std::vector<CanvasEntity>> result, std::vector<CanvasLabel> labels = {}, std::vector<CanvasReference> references = {},
        std::optional<std::vector<CanvasRoofOpeningControls>> child_controls = std::nullopt,
        std::optional<CanvasSelectionFrame> cohort_frame = std::nullopt);
    // Display-only twin of completeEntityTransformPreview for uniform resize,
    // rotation, axis resize and cohort/group transforms (see the move lane).
    [[nodiscard]] CanvasPreviewDisplayState entityTransformPreviewDisplayState() const;
    bool displayEntityTransformPreview(const CanvasPreviewDisplayState& state,
        std::vector<CanvasEntity> result, std::vector<CanvasLabel> labels = {},
        std::vector<CanvasReference> references = {},
        std::optional<std::vector<CanvasRoofOpeningControls>> child_controls = std::nullopt,
        std::optional<CanvasSelectionFrame> cohort_frame = std::nullopt);
    void setEntitiesAxisResizeStarted(std::function<void(QStringList)> callback);
    void setEntitiesAxisResizePreviewRequested(std::function<std::optional<std::vector<CanvasEntity>>(
        QStringList, double, double, Vec2, std::uint64_t)> callback);
    void setEntitiesAxisResizeRequested(std::function<bool(QStringList, double, double, Vec2)> callback);
    // Local-axis scales around the model-space midpoint of the opposite edge.
    // Capability gating belongs to the document; rejected previews restore.
    void setEntityAxisResizeRequested(
        std::function<bool(QString, double, double, Vec2)> callback);
    // Uses the transform serial/completion protocol with local-axis scales
    // and the model-space anchor. Unmarked nullopt keeps the affine preview.
    void setEntityAxisResizePreviewRequested(std::function<std::optional<std::vector<CanvasEntity>>(
        QString, double, double, Vec2, std::uint64_t)> callback);
    // Analytical document projection supplies opening and host-wall overrides
    // for interactive rendering only. nullopt rejects the candidate unless
    // the callback marks this serial pending for deferred exact projection.
    // The bool pins the start jamb when true, or the end jamb when false.
    void setOpeningWidthPreviewRequested(std::function<std::optional<std::vector<CanvasEntity>>(
        QString, double, bool, std::uint64_t)> callback);
    // UI-thread deferred preview protocol. Capture the serial inside the
    // callback, mark it pending, and complete with exact proposal geometry
    // and associated labels. Empty label text clears its retained presentation.
    // Changed effective proposals, cancellation, and scene replacement retire
    // old serials. Identical consecutive proposals share work only while that
    // work is running, pending or valid; after a rejection or failure the same
    // parameters are requested again. A/B/A still retires the first A.
    // Completion never persists.
    [[nodiscard]] std::uint64_t openingWidthPreviewSerial() const noexcept {
        return m_opening_width_preview_serial;
    }
    [[nodiscard]] bool openingWidthPreviewPending() const noexcept {
        return m_opening_width_preview_pending;
    }
    [[nodiscard]] const std::vector<CanvasEntity>& openingWidthPreviewEntities() const noexcept {
        return m_opening_width_entities_preview;
    }
    [[nodiscard]] const std::vector<CanvasLabel>& openingWidthPreviewLabels() const noexcept {
        return m_opening_width_labels_preview;
    }
    bool markOpeningWidthPreviewPending(std::uint64_t serial);
    bool completeOpeningWidthPreview(std::uint64_t serial,
        std::optional<std::vector<CanvasEntity>> result, std::vector<CanvasLabel> labels = {});
    // Display-only twin of completeOpeningWidthPreview, also for corner-window
    // legs (see the move lane).
    [[nodiscard]] CanvasPreviewDisplayState openingWidthPreviewDisplayState() const;
    bool displayOpeningWidthPreview(const CanvasPreviewDisplayState& state,
        std::vector<CanvasEntity> result, std::vector<CanvasLabel> labels = {});
    void setOpeningWidthResizeRequested(
        std::function<bool(QString, double, bool, std::uint64_t)> callback);
    // Same deferred serial protocol as ordinary opening widths. Leg is 0 or 1;
    // its shared-corner jamb stays pinned and the scale is source-relative.
    void setCornerWindowWidthPreviewRequested(std::function<std::optional<std::vector<CanvasEntity>>(
        QString, std::size_t, double, std::uint64_t)> callback);
    void setCornerWindowWidthResizeRequested(
        std::function<bool(QString, std::size_t, double, std::uint64_t)> callback);
    // Screen-only horizontal mouth controls. Publish after setEntities, which
    // retires their source capture. Duplicate identities/invalid frames refuse.
    void setRoofOpeningControls(std::vector<CanvasRoofOpeningControls> controls);
    [[nodiscard]] std::uint64_t roofOpeningControlsGeneration() const noexcept {
        return m_roof_opening_controls_generation;
    }
    void setSelectedRoofOpenings(std::vector<CanvasRoofOpeningTarget> targets);
    void setSelectedRoofOpening(std::optional<CanvasRoofOpeningTarget> target);
    [[nodiscard]] const std::vector<CanvasRoofOpeningControls>& roofOpeningControls() const noexcept {
        return m_roof_opening_controls;
    }
    // Compatibility view is empty for zero or multiple selected children.
    [[nodiscard]] const std::optional<CanvasRoofOpeningTarget>& selectedRoofOpening() const noexcept {
        return m_selected_roof_opening;
    }
    [[nodiscard]] const std::vector<CanvasRoofOpeningTarget>& selectedRoofOpenings() const noexcept {
        return m_selected_roof_openings;
    }
    // Exact painted child provenance for context actions; a roof owner ID
    // alone cannot distinguish its body from a selected hosted child.
    [[nodiscard]] std::optional<CanvasRoofOpeningTarget> selectedRoofOpeningAtModelPoint(Vec2 point) const;
    void setRoofOpeningSelectionClicked(std::function<bool(CanvasRoofOpeningTarget, bool)> callback);
    // One authoritative selection decision receives all independent owner and
    // typed child hits. Canvas never mutates the cohort before this callback.
    void setRoofOpeningSelectionMarqueeRequested(
        std::function<bool(QStringList, std::vector<CanvasRoofOpeningTarget>, bool)> callback);
    void setRoofOpeningSelectionRequested(std::function<bool(CanvasRoofOpeningTarget)> callback);
    void setRoofOpeningDoubleClicked(std::function<void(CanvasRoofOpeningTarget)> callback);
    void setRoofOpeningEditStarted(std::function<void(CanvasRoofOpeningTarget)> callback);
    void setRoofOpeningPreviewRequested(
        std::function<std::optional<Boundary>(CanvasRoofOpeningEdit, std::uint64_t)> callback);
    void setRoofOpeningEditRequested(
        std::function<bool(CanvasRoofOpeningEdit, std::uint64_t)> callback);
    void setRoofOpeningEditCanceled(std::function<void()> callback);
    void setRoofOpeningGroupEditStarted(
        std::function<void(std::vector<CanvasRoofOpeningTarget>)> callback);
    void setRoofOpeningGroupPreviewRequested(
        std::function<std::optional<Boundary>(CanvasRoofOpeningGroupEdit, std::uint64_t)> callback);
    void setRoofOpeningGroupEditRequested(
        std::function<bool(CanvasRoofOpeningGroupEdit, std::uint64_t)> callback);
    void setRoofOpeningGroupEditCanceled(std::function<void()> callback);
    [[nodiscard]] std::uint64_t roofOpeningGroupPreviewSerial() const noexcept {
        return m_roof_opening_group_serial;
    }
    [[nodiscard]] bool roofOpeningGroupPreviewPending() const noexcept {
        return m_roof_opening_group_pending || m_roof_opening_group_release_pending;
    }
    [[nodiscard]] const std::optional<CanvasRoofOpeningGroupEdit>& roofOpeningGroupPreviewEdit() const noexcept {
        return m_roof_opening_group_edit;
    }
    [[nodiscard]] const std::optional<Boundary>& roofOpeningGroupPreviewBoundary() const noexcept {
        return m_roof_opening_group_boundary;
    }
    [[nodiscard]] const std::vector<CanvasRoofOpeningControls>& roofOpeningGroupPreviewControls() const noexcept {
        return m_roof_opening_group_preview_controls;
    }
    bool markRoofOpeningGroupPreviewPending(std::uint64_t serial);
    // Complete controls are mandatory, including for an inline completion.
    // A boundary alone cannot authorize or approximate the member footprints.
    bool completeRoofOpeningGroupPreview(std::uint64_t serial,
        std::vector<CanvasRoofOpeningControls> admitted_controls, Boundary outline, bool valid);
    // UI-thread protocol: mark inside the preview callback before returning
    // nullopt. Release waits for the exact final serial; cancellation and every
    // new candidate retire old serials. Completion never changes the model.
    [[nodiscard]] std::uint64_t roofOpeningPreviewSerial() const noexcept {
        return m_roof_opening_preview_serial;
    }
    [[nodiscard]] bool roofOpeningPreviewPending() const noexcept {
        return m_roof_opening_preview_pending || m_roof_opening_release_pending;
    }
    [[nodiscard]] const std::optional<Boundary>& roofOpeningPreviewBoundary() const noexcept {
        return m_roof_opening_boundary_preview;
    }
    [[nodiscard]] const std::optional<CanvasRoofOpeningEdit>& roofOpeningPreviewEdit() const noexcept {
        return m_roof_opening_edit_preview;
    }
    bool markRoofOpeningPreviewPending(std::uint64_t serial);
    // The exact host-admitted candidate may resolve onto a different roof
    // facet. Its frame replaces the proposal before any waiting release;
    // invalid supplied frames reject the entire preview.
    bool completeRoofOpeningPreview(std::uint64_t serial, std::optional<Boundary> result,
        std::optional<CanvasRoofOpeningFrame> admitted_frame = std::nullopt);
    // Exact document projection for a selected stable boundary vertex. The
    // returned entities override screen geometry only, including related owners.
    // nullopt rejects unless the callback marks its current serial pending.
    void setBoundaryVertexPreviewRequested(std::function<std::optional<std::vector<CanvasEntity>>(
        QString, QString, Vec2, std::uint64_t)> callback);
    [[nodiscard]] std::uint64_t boundaryVertexPreviewSerial() const noexcept {
        return m_boundary_vertex_preview_serial;
    }
    [[nodiscard]] bool boundaryVertexPreviewPending() const noexcept {
        return m_boundary_vertex_preview_pending || m_vertex_release_pending;
    }
    bool markBoundaryVertexPreviewPending(std::uint64_t serial);
    bool completeBoundaryVertexPreview(std::uint64_t serial,
        std::optional<std::vector<CanvasEntity>> result,
        std::vector<CanvasLabel> labels = {},
        std::optional<CanvasBoundaryPreviewMetrics> metrics = std::nullopt);
    // Display-only twin of completeBoundaryVertexPreview (see the move lane).
    [[nodiscard]] CanvasPreviewDisplayState boundaryVertexPreviewDisplayState() const;
    bool displayBoundaryVertexPreview(const CanvasPreviewDisplayState& state,
        std::vector<CanvasEntity> result, std::vector<CanvasLabel> labels = {},
        std::optional<CanvasBoundaryPreviewMetrics> metrics = std::nullopt);
    // Read-only exact interactive overrides; committed/exported entities stay separate.
    [[nodiscard]] const std::vector<CanvasEntity>& boundaryVertexPreviewEntities() const noexcept {
        return m_boundary_vertex_entities_preview;
    }
    [[nodiscard]] const std::vector<CanvasLabel>& boundaryVertexPreviewLabels() const noexcept {
        return m_boundary_vertex_labels_preview;
    }
    [[nodiscard]] const std::optional<CanvasBoundaryPreviewMetrics>&
    boundaryVertexPreviewMetrics() const noexcept {
        return m_boundary_vertex_metrics_preview;
    }
    // Publishes one selected vertex's absolute canvas-view target. The
    // controller maps it through the captured view before model admission;
    // final admission recomputes the edit rather than trusting preview geometry.
    void setBoundaryVertexMoveRequested(
        std::function<bool(QString, QString, Vec2, std::uint64_t)> callback);
    void setSymbolDropped(std::function<void(QString, double, Vec2)> callback,
                          std::function<bool(const QString&)> uses_raw_point = {});
    // The four-argument provider opts into wall alignment; legacy drops keep
    // their authored angle. The last argument is relative view rotation.
    void setSymbolDropped(std::function<void(QString, double, Vec2, double)> callback,
                          std::function<bool(const QString&)> uses_raw_point = {});
    // Read/copy during the preview callback: zero for the raw query, then the
    // resolved relative rotation for the fresh query at the final position.
    [[nodiscard]] double symbolDragPreviewRotationRadians() const noexcept {
        return m_symbol_drag_preview_rotation_radians;
    }
    // Pure, screen-only geometry at the same raw or snapped point used by drop.
    // Hovering never invokes the armed click-placement command.
    void setSymbolDragPreviewRequested(
        std::function<std::optional<CanvasEntity>(const QString&, double, Vec2)> callback);
    [[nodiscard]] std::uint64_t symbolDragPreviewSerial() const noexcept {
        return m_symbol_drag_preview_serial;
    }
    [[nodiscard]] bool symbolDragPreviewActive() const noexcept { return m_symbol_drag_active; }
    // UI-thread completion replaces only the interactive ghost for the current drag.
    bool completeSymbolDragPreview(std::uint64_t serial, std::optional<CanvasEntity> preview);
    void setAreaClassDropped(std::function<bool(QString, Vec2)> callback,
        std::function<void()> malformed_drop_rejected = {});
    // Interaction projection only; authoritative geometry is never changed.
    [[nodiscard]] static bool containsAreaPoint(const Boundary& boundary, Vec2 point);
    [[nodiscard]] QStringList areaIdsAt(Vec2 point) const;
    void setAreaClassCaption(QString caption);
    void setCursorMoved(std::function<void(Vec2)> callback);
    // Emitted only on a stationary right-button release. The target is the
    // painted entity under the pointer, or an empty string for canvas space.
    void setRightClicked(std::function<void(Vec2, QString)> callback);
    // Keyboard context uses the visible selection or canvas center, with a
    // global Qt logical-pixel anchor and no pointer hit or selection change.
    void setKeyboardContextMenuRequested(std::function<void(Vec2, QPoint)> callback);
    void setFinishRequested(std::function<void()> callback);
    void setPendingDimensionTargetRequested(
        std::function<std::optional<CanvasPendingDimensionTarget>()> callback);
    void setPendingDimensionOrientationRequested(
        std::function<void(CanvasPendingDimensionTarget, bool horizontal)> callback);
    void setPendingDimensionOmissionRequested(
        std::function<void(CanvasPendingDimensionTarget)> callback);
    void setCancelRequested(std::function<void()> callback);
    void setPreciseInputRequested(std::function<void()> callback);
    void setBayWindowReturnRequested(std::function<void()> callback);
    void setWitnessAlignmentRequested(std::function<void(bool horizontal)> callback);
    void setDirectionalAlignmentRequested(
        std::function<void(int dx, int dy, bool intersections_only)> callback);
    void setDrawingCornerJumpRequested(std::function<bool()> callback);
    void setDrawingTravelRequested(std::function<bool(int dx, int dy)> callback);
    void setDrawingPenUpRequested(std::function<bool()> callback);
    // Exact world-axis targets from visible structural source geometry. Ctrl
    // uses endpoint coordinates; Ctrl+Shift requires an actual ray contact.
    [[nodiscard]] std::optional<Vec2> directionalDrawingAlignment(
        Vec2 origin, int dx, int dy, bool intersections_only) const;
    void setAutoCloseDrawingRequested(std::function<void()> callback);
    [[nodiscard]] bool drawingCommandIdle() const noexcept;
    // A numeric key can start the host's exact drawing input. The host owns
    // applicability, parsing and document mutation; false preserves shortcuts.
    void setDrawingTextRequested(std::function<bool(const QString&)> callback);
    void setDraftUndoRequested(std::function<void()> callback);
    void setDraftRedoRequested(std::function<void()> callback);
    void setDrawingBackspaceRequested(std::function<bool()> callback) {
        m_drawing_backspace_requested = std::move(callback);
    }
    void setSelectionNudgeRequested(std::function<bool(int dx, int dy, bool fine)> callback) {
        m_selection_nudge_requested = std::move(callback);
    }
    void setTentativeBulgeAdjustRequested(std::function<bool(double delta_radians)> callback) {
        m_tentative_bulge_adjust_requested = std::move(callback);
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    bool event(QEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dragLeaveEvent(QDragLeaveEvent* event) override;
    void dropEvent(QDropEvent* event) override;

private:
    [[nodiscard]] bool admitInteraction(bool context = false);
    void notifyNavigationChanged(Vec2 previous_center, double previous_scale);
    void clearSymbolDragPreview();
    void updatePlacementModifiers(Qt::KeyboardModifiers modifiers);
    [[nodiscard]] bool updateSymbolDragPreview(const QMimeData* mime, QPointF position);
    [[nodiscard]] std::optional<Vec2> symbolDropPoint(const QString& id, double scale,
        QPointF position, std::optional<CanvasEntity>* preview = nullptr);
    using PerformanceClock = std::chrono::steady_clock;
    std::function<void(PerformanceMetric, PerformanceClock::duration)> m_performance_measured;
    std::vector<std::pair<PerformanceMetric, PerformanceClock::time_point>> m_pending_measurements;
    std::size_t m_measurement_generation{};

    void pointerPress(QPointF position, Qt::MouseButton button,
                      Qt::KeyboardModifiers modifiers = Qt::NoModifier);
    void pointerMove(QPointF position, Qt::KeyboardModifiers modifiers = Qt::NoModifier);
    void pointerRelease(QPointF position, Qt::MouseButton button,
                        Qt::KeyboardModifiers modifiers = Qt::NoModifier);
    void resetGesture();
    void resetTabletInput();
    void retireDisconnectedTablet();
    enum class SnapKind { none, grid, length, endpoint, midpoint, intersection, arc_center,
                          on_wall, on_boundary, alignment, perpendicular,
                          wall_face, object_edge };
    struct SnapResult {
        Vec2 point{};
        SnapKind kind{SnapKind::none};
        std::optional<Vec2> anchor;
        std::optional<Segment> guide;
        bool wall_aligned{};
    };
    [[nodiscard]] SnapResult snapResult(QPointF point) const;
    [[nodiscard]] Boundary objectSnapEdges(const CanvasEntity& entity) const;
    struct ObjectTranslationSnap {
        Vec2 delta{};
        SnapResult cue;
        bool maximum_support{};
        double rotation_radians{};
    };
    [[nodiscard]] std::optional<ObjectTranslationSnap> objectTranslationSnap(
        const std::vector<Boundary>& footprints, Vec2 raw_delta,
        const QStringList& excluded_ids = {}) const;
    [[nodiscard]] std::optional<ObjectTranslationSnap> objectRotationSnap(
        const CanvasEntity& source, Vec2 raw_delta, Vec2 press_point,
        const ObjectTranslationSnap& contact) const;
    std::optional<SnapResult> m_object_translation_snap;
    [[nodiscard]] std::optional<Vec2> drawingOrigin() const;
    void handleTouchEvent(QTouchEvent& event);
    void resetTouchInput();
    [[nodiscard]] std::optional<std::pair<Vec2, Vec2>> committedContentBounds() const;
    [[nodiscard]] std::optional<std::pair<Vec2, Vec2>> contentBounds(bool include_drafts = false) const;
    [[nodiscard]] std::optional<QRectF> selectionBounds(const QRectF& viewport) const;
    [[nodiscard]] std::optional<QRectF> selectionFrame(const QRectF& viewport) const;
    [[nodiscard]] bool selectionFrameContains(QPointF point, const QRectF& viewport) const;
    [[nodiscard]] std::optional<QRectF> computeSelectionBounds(const QRectF& viewport) const;
    [[nodiscard]] std::optional<QRectF> computeSelectionFrame(const QRectF& viewport) const;
    [[nodiscard]] QByteArray retainedSelectionKey(const QRectF& viewport, bool model_axes = false) const;
    [[nodiscard]] bool hasInteractivePresentation() const;
    void invalidateRetainedPresentation();
    void invalidateRetainedSelection();
    void ensureRetainedSelection() const;
    enum class SelectionHandle { none, resize, rotate, left, right, top, bottom };
    [[nodiscard]] std::optional<CanvasSelectionFrame> entitySelectionAxes(
        const CanvasEntity& entity) const;
    [[nodiscard]] std::optional<CanvasSelectionFrame> selectionAxes() const;
    [[nodiscard]] std::optional<CanvasSelectionFrame> computeSelectionAxes() const;
    [[nodiscard]] std::optional<CanvasSelectionFrame> wallGroupRotationAxes() const;
    [[nodiscard]] std::optional<CanvasSelectionFrame> wallGroupFrameForAxes(
        const CanvasSelectionFrame& orientation, bool exact_preview) const;
    [[nodiscard]] const std::vector<CanvasLabel>& positionedLabels(
        const QFont& base_font, const QPaintDevice* device, double scale,
        double dpi, bool output, bool content_only = false, Vec2 layout_origin = {},
        bool floor_ghost = false) const;
    [[nodiscard]] std::vector<QRectF> selectionAnnotationFootprints(
        const QRectF& viewport, const QFont& base_font) const;
    [[nodiscard]] QTransform selectionControlTransform(const QRectF& viewport) const;
    [[nodiscard]] QRectF selectionControlRect(const QRectF& viewport) const;
    [[nodiscard]] QPointF selectionHandlePoint(QPointF anchor, QPointF preferred_direction,
        const QRectF& viewport, const std::vector<QRectF>& annotation_footprints) const;
    [[nodiscard]] QPointF selectionRotationPoint(
        const QRectF& viewport, const std::vector<QRectF>& annotation_footprints) const;
    void drawSelectionDimensions(QPainter& painter, const QRectF& viewport,
        const std::vector<QRectF>& annotation_footprints, bool placement_preview = false) const;
    [[nodiscard]] SelectionHandle selectionHandleAt(QPointF point,
                                                     const QRectF& viewport) const;
    struct VertexHandleHit {
        QString entity_id;
        QString vertex_id;
        Vec2 source_position{};
        std::uint64_t source_revision{};
    };
    [[nodiscard]] std::optional<VertexHandleHit> vertexHandleAt(
        QPointF point, const QRectF& viewport) const;
    [[nodiscard]] SnapResult wallEndpointInputPoint(const CanvasEntity& entity,
        const VertexHandleHit& handle, Vec2 target) const;
    void updateBoundaryVertexPreview(QPointF point);
    bool applyBoundaryVertexPreview(std::uint64_t serial,
        std::optional<std::vector<CanvasEntity>> result,
        std::vector<CanvasLabel> labels = {},
        std::optional<CanvasBoundaryPreviewMetrics> metrics = std::nullopt,
        const CanvasPreviewDisplayState* display = nullptr);
    void drawVertexHandles(QPainter& painter, const QRectF& viewport) const;
    struct OpeningWidthHandleHit {
        QString entity_id;
        CanvasOpeningWidthControls source;
        bool keep_start_jamb{};
        std::optional<std::size_t> corner_leg;
    };
    [[nodiscard]] const CanvasEntity* selectedOpening() const;
    [[nodiscard]] std::optional<OpeningWidthHandleHit> openingWidthHandleAt(
        QPointF point, const QRectF& viewport) const;
    [[nodiscard]] const CanvasEntity& interactiveEntity(const CanvasEntity& entity) const;
    // A displayed result is the last verified exact projection of this gesture
    // (current or superseded). It is paint state only: current admission stays
    // with the *_preview_valid/pending flags. Cleared whenever a current
    // proposal is invalid, unserved or failed, so it can never be revived.
    [[nodiscard]] bool movePreviewDisplayed() const { return m_move_display.has_value(); }
    [[nodiscard]] bool transformPreviewDisplayed() const { return m_transform_display.has_value(); }
    [[nodiscard]] bool vertexPreviewDisplayed() const { return m_boundary_vertex_display.has_value(); }
    [[nodiscard]] bool openingWidthPreviewDisplayed() const { return m_opening_width_display.has_value(); }
    // Local feedback is painted for the current pointer while exact work is
    // absent or pending: from the source, or as a residual on a displayed result.
    [[nodiscard]] bool localMovePreview() const {
        return !m_move_preview_exact || m_move_preview_pending;
    }
    [[nodiscard]] bool localTransformPreview() const {
        if (!m_transform_preview_exact) return true;
        if (!m_transform_preview_pending) return false;
        return !m_transform_display ||
            (m_transform_display->m_scale > 0.0 && m_transform_display->m_axis_x > 0.0 &&
             m_transform_display->m_axis_y > 0.0 && std::isfinite(m_transform_display->m_scale) &&
             std::isfinite(m_transform_display->m_axis_x) && std::isfinite(m_transform_display->m_axis_y));
    }
    // Paint-only motion from the displayed result (or the source) to the
    // current proposal. Never used for admission, hit testing or snapping.
    struct MoveMotion {
        Vec2 delta{};
        double rotation{};
        Vec2 pivot{};
        [[nodiscard]] Vec2 map(Vec2 point) const {
            if (rotation == 0.0) return {point.x + delta.x, point.y + delta.y};
            const auto c = std::cos(rotation), s = std::sin(rotation);
            const auto x = point.x - pivot.x, y = point.y - pivot.y;
            return {pivot.x + c*x - s*y + delta.x, pivot.y + s*x + c*y + delta.y};
        }
        [[nodiscard]] QTransform transform() const {
            QTransform result;
            result.translate(delta.x, delta.y);
            if (rotation != 0.0) {
                result.translate(pivot.x, pivot.y);
                result.rotate(rotation * 180.0 / std::numbers::pi);
                result.translate(-pivot.x, -pivot.y);
            }
            return result;
        }
    };
    struct TransformMotion {
        double scale{1.0};
        double rotation{};
        double axis_x{1.0};
        double axis_y{1.0};
    };
    // substituted: the painted body comes from the displayed result.
    [[nodiscard]] std::optional<MoveMotion> localMoveMotion(bool substituted = true) const;
    [[nodiscard]] TransformMotion localTransformMotion(bool substituted = true) const;
    // True when the selected body is painted from a displayed exact result
    // (so its frame derives from that result, not from the source).
    [[nodiscard]] bool selectionDisplayed() const;
    [[nodiscard]] CanvasPreviewDisplayState moveDisplayState() const;
    [[nodiscard]] CanvasPreviewDisplayState transformDisplayState() const;
    [[nodiscard]] CanvasPreviewDisplayState vertexDisplayState() const;
    [[nodiscard]] CanvasPreviewDisplayState openingWidthDisplayState() const;
    // A display-only ticket is admitted for superseded, still-pending work of
    // the same active gesture; it is newer than the displayed result.
    [[nodiscard]] bool displayTicketAdmitted(const CanvasPreviewDisplayState& state,
        CanvasPreviewDisplayState::Lane lane, const std::optional<CanvasPreviewDisplayState>& displayed,
        std::uint64_t floor, std::uint64_t current, bool pending) const;
    // Drop every displayed result of a lane. The floor retires older tickets.
    void clearMoveDisplay();
    void clearTransformDisplay();
    void clearVertexDisplay();
    void clearOpeningWidthDisplay();
    using EntityPresentationIndex = QHash<QString, QHash<QString, std::size_t>>;
    static void rebuildEntityPresentationIndex(EntityPresentationIndex& index,
        const std::vector<CanvasEntity>& entities);
    [[nodiscard]] static const CanvasEntity* indexedPreviewEntity(
        const CanvasEntity& entity, const std::vector<CanvasEntity>& previews,
        const EntityPresentationIndex& index);
    [[nodiscard]] const CanvasReference& interactiveReference(const CanvasReference& reference) const;
    // display != nullptr: display-only completion of a superseded ticket. It
    // validates against that ticket and changes no admission/release state.
    bool applyEntitiesMovePreview(std::uint64_t serial,
        std::optional<std::vector<CanvasEntity>> result, std::vector<CanvasLabel> labels = {}, std::vector<CanvasReference> references = {},
        std::optional<std::vector<CanvasRoofOpeningControls>> child_controls = std::nullopt,
        const CanvasPreviewDisplayState* display = nullptr);
    void captureOpeningMove(QPointF point);
    void updateEntitiesMovePreview(QPointF point, Qt::KeyboardModifiers modifiers);
    void updateEntityTransformPreview();
    bool applyEntityTransformPreview(std::uint64_t serial,
        std::optional<std::vector<CanvasEntity>> result, std::vector<CanvasLabel> labels = {}, std::vector<CanvasReference> references = {},
        std::optional<std::vector<CanvasRoofOpeningControls>> child_controls = std::nullopt,
        std::optional<CanvasSelectionFrame> cohort_frame = std::nullopt,
        const CanvasPreviewDisplayState* display = nullptr);
    [[nodiscard]] bool axisResizeCohortEnabled() const;
    [[nodiscard]] bool axisResizeCohortChildrenQualified() const;
    [[nodiscard]] bool axisResizeCohortCaptureCurrent() const;
    [[nodiscard]] bool validAxisResizeCohortPreview(const std::vector<CanvasEntity>& entities,
        const std::vector<CanvasLabel>& labels, const std::vector<CanvasReference>& references) const;
    void finishEntityTransformPreview(std::uint64_t serial);
    void finishBoundaryVertexPreview(std::uint64_t serial);
    void updateOpeningWidthPreview(QPointF point, Qt::KeyboardModifiers modifiers);
    bool applyOpeningWidthPreview(std::uint64_t serial,
        std::optional<std::vector<CanvasEntity>> result, std::vector<CanvasLabel> labels = {},
        const CanvasPreviewDisplayState* display = nullptr);
    void drawOpeningWidthHandles(QPainter& painter, const QRectF& viewport) const;
    [[nodiscard]] bool hasMixedSemanticSelection() const noexcept {
        return !m_selected_ids.isEmpty() && !m_selected_roof_openings.empty();
    }
    [[nodiscard]] bool mixedRigidSelectionEnabled() const noexcept {
        return m_mixed_selection_rigid_transform_enabled && hasMixedSemanticSelection();
    }
    [[nodiscard]] bool mixedSelectionEnabled() const noexcept {
        return (m_mixed_selection_rigid_transform_enabled || m_mixed_selection_scale_enabled) &&
            hasMixedSemanticSelection();
    }
    [[nodiscard]] std::optional<CanvasSelectionFrame> mixedSelectionAxes() const;
    bool captureMixedSelection();
    [[nodiscard]] bool mixedSelectionCaptureCurrent() const;
    [[nodiscard]] bool validMixedChildPreview(
        const std::optional<std::vector<CanvasRoofOpeningControls>>& controls) const;
    [[nodiscard]] bool validMixedOrdinaryPreview(const std::vector<CanvasEntity>& entities,
        const std::vector<CanvasLabel>& labels, const std::vector<CanvasReference>& references) const;
    [[nodiscard]] bool mixedRotationEnabled() const;
    [[nodiscard]] bool mixedScaleEnabled() const;
    [[nodiscard]] const CanvasRoofOpeningControls* selectedRoofOpeningControls() const;
    [[nodiscard]] std::optional<CanvasRoofOpeningControls> roofOpeningAt(QPointF point) const;
    [[nodiscard]] std::vector<CanvasRoofOpeningTarget> roofOpeningTargetsAt(QPointF point) const;
    [[nodiscard]] bool roofOpeningSelected(const CanvasRoofOpeningTarget& target) const;
    [[nodiscard]] std::vector<CanvasRoofOpeningTarget> roofOpeningRectangleHits(
        const QRectF& rectangle, bool crossing) const;
    // Local-axis signs in {-1,0,1}: zero leaves an axis unchanged; {0,0}
    // moves the body. The exclusive {2,2} sentinel rotates without resizing.
    [[nodiscard]] std::optional<Vec2> roofOpeningHandleAt(QPointF point) const;
    [[nodiscard]] Vec2 roofOpeningLocalPoint(QPointF point, const CanvasRoofOpeningFrame& frame) const;
    [[nodiscard]] Vec2 roofOpeningPhysicalPoint(QPointF point, const CanvasRoofOpeningFrame& frame) const;
    [[nodiscard]] QPolygonF roofOpeningFramePolygon(const CanvasRoofOpeningFrame& frame,
                                                  const QRectF& viewport) const;
    [[nodiscard]] QPointF roofOpeningRotationHandle(const CanvasRoofOpeningFrame& frame,
                                                    const QRectF& viewport) const;
    void updateRoofOpeningPreview(QPointF point, Qt::KeyboardModifiers modifiers);
    bool applyRoofOpeningPreview(std::uint64_t serial, std::optional<Boundary> result);
    void finishRoofOpeningPreview(std::uint64_t serial);
    void drawRoofOpeningControls(QPainter& painter, const QRectF& viewport) const;
    [[nodiscard]] std::optional<CanvasRoofOpeningFrame> roofOpeningGroupFrame(
        const std::vector<CanvasRoofOpeningControls>& controls) const;
    [[nodiscard]] std::optional<CanvasRoofOpeningFrame> selectedRoofOpeningGroupFrame() const;
    [[nodiscard]] std::optional<Vec2> roofOpeningGroupHandleAt(QPointF point) const;
    [[nodiscard]] bool roofOpeningGroupContains(QPointF point) const;
    [[nodiscard]] bool roofOpeningGroupCaptureCurrent() const;
    // Paint-only: carries the displayed (or source) mouths to the current edit.
    [[nodiscard]] std::optional<QTransform> roofOpeningGroupResidual() const;
    void updateRoofOpeningGroupPreview(QPointF point, Qt::KeyboardModifiers modifiers);
    void finishRoofOpeningGroupPreview(std::uint64_t serial);
    void drawRoofOpeningGroupControls(QPainter& painter, const QRectF& viewport) const;
    void drawSelectionFrame(QPainter& painter, const QRectF& viewport,
        const std::vector<QRectF>& annotation_footprints) const;
    void drawSelectionCaption(QPainter& painter, const QRectF& viewport,
                              QColor background) const;
    [[nodiscard]] bool navigateOverviewMap(QPointF position);
    void drawOverviewMap(QPainter& painter) const;
    [[nodiscard]] QPointF toScreen(Vec2 point, const QRectF& viewport) const;
    [[nodiscard]] Vec2 toModel(QPointF point, const QRectF& viewport) const;
    [[nodiscard]] Vec2 snapped(Vec2 point) const;
    [[nodiscard]] QString hitTest(QPointF point, bool filtered = true,
                                  QStringList* overlapping = nullptr) const;
    [[nodiscard]] bool matchesSelectionFilter(const QString& id) const;
    [[nodiscard]] bool matchesSelectionType(const QString& type) const;
    [[nodiscard]] bool selectionInteractionEnabled() const;
    [[nodiscard]] QString contextTarget(QPointF point) const;
    [[nodiscard]] Vec2 dragDelta(QPointF position) const;
    [[nodiscard]] QStringList rectangleHits(const QRectF& rectangle, bool crossing) const;
    [[nodiscard]] std::optional<Vec2> closingAnchor(QPointF point) const;
    [[nodiscard]] bool areaVertexSnapActive() const;
    [[nodiscard]] bool vertexClickStartsDrawing(QPointF point) const;
    [[nodiscard]] Vec2 inputPoint(QPointF point) const;
    void updatePointerCursor(QPointF point);
    void updateCursor(QPointF point);
    void drawGrid(QPainter& painter, const QRectF& viewport, double scale,
                  Vec2 view_center) const;
    void drawReferenceGrids(QPainter& painter) const;
    void drawReferenceGridLabels(QPainter& painter, const QRectF& viewport,
                                 double scale, Vec2 view_center, bool output,
                                 QColor background,
                                 std::optional<double> paper_pixels_per_mm) const;
    void drawCursorReadout(QPainter& painter, const QRectF& viewport,
                           QColor background) const;
    void drawDrawingWitnesses(QPainter& painter, const QRectF& viewport, double scale,
                              Vec2 view_center, QColor background) const;
    struct EntityGeometry {
        QPainterPath stroke;
        std::optional<QPainterPath> fill;
        // Conservative model-space control-point bounds, independent of view
        // and selection. Missing/unsafe bounds keep the original draw path.
        std::optional<QRectF> bounds;
    };
    void ensurePublishedEntityGeometry() const;
    void ensurePublishedGeometryIndex() const;
    struct LocalSnapTarget {
        std::size_t entity_index{};
        std::size_t target_index{};
        bool segment{};
    };
    void ensureLocalSnapIndex() const;
    [[nodiscard]] std::optional<std::vector<LocalSnapTarget>> retainedSnapCandidates(
        QPointF point, double radius_pixels,
        std::optional<Vec2> alignment_anchor = std::nullopt,
        bool retained_source_targets = false) const;
    void ensureEntityHitIndex() const;
    [[nodiscard]] std::optional<std::vector<std::size_t>> entityHitCandidates(
        QPointF point, double hit_pixels) const;
    [[nodiscard]] std::optional<std::vector<std::size_t>> labelHitCandidates(
        QPointF point, double hit_pixels) const;
    [[nodiscard]] std::optional<std::vector<std::size_t>> visiblePublishedEntityIndices(
        const QTransform& model_to_device, const QTransform& canvas_to_device,
        const QRectF& device_viewport) const;
    void drawEntity(QPainter& painter, const CanvasEntity& entity, bool output,
                    QColor background,
                    std::optional<double> paper_pixels_per_mm,
                    const EntityGeometry* geometry = nullptr) const;
    void drawSegment(QPainter& painter, const Segment& segment) const;
    void drawLabels(QPainter& painter, const QRectF& viewport, double scale,
                    Vec2 view_center, bool output, QColor background,
                    std::optional<double> paper_pixels_per_mm,
                    std::vector<QRectF>* annotation_footprints = nullptr,
                    bool content_only = false, bool floor_ghost = false,
                    const std::vector<CanvasLabel>* explicit_labels = nullptr) const;
    void drawReference(QPainter& painter, const CanvasReference& reference) const;
    enum class SceneLayer { committed, screen_with_floor_ghost, floor_ghost };
    void renderSceneWithTransform(QPainter& painter, const QRectF& viewport,
                                  bool fit_to_content, QColor background,
                                  std::optional<double> explicit_scale,
                                  std::optional<Vec2> explicit_center,
                                  std::optional<double> paper_pixels_per_mm = std::nullopt,
                                  bool content_only = false,
                                  SceneLayer layer = SceneLayer::committed) const;

    std::vector<CanvasEntity> m_entities;
    // These indices and IDs belong to owned retained inputs, not document IDs
    // or revisions. Every replacement and selected-flag update invalidates them.
    mutable bool m_retained_selection_ready{};
    mutable QStringList m_retained_selected_ids;
    mutable std::vector<std::size_t> m_selected_entity_indices;
    mutable bool m_has_selected_label{};
    mutable bool m_has_selected_reference{};
    // Admission belongs to the retained source/selection inputs. Their existing
    // invalidation paths also retire this cache; live gesture/view checks do not.
    mutable bool m_axis_resize_cohort_admission_ready{};
    mutable bool m_axis_resize_cohort_admitted{};
    mutable QHash<QString, QHash<QString, QString>> m_axis_resize_cohort_presentations;
    mutable std::vector<std::size_t> m_axis_resize_cohort_label_indices;
    struct SelectionRectCache {
        QByteArray key;
        std::optional<QRectF> bounds;
    };
    mutable SelectionRectCache m_selection_bounds_cache;
    mutable SelectionRectCache m_selection_frame_cache;
    mutable QByteArray m_selection_axes_key;
    mutable std::optional<CanvasSelectionFrame> m_selection_axes_cache;
    // Model-space paths belong only to the current published vector. Selection
    // flags may change in place; every setEntities replacement clears the cache.
    // Preview projections and committed print/export never consume these paths.
    mutable std::vector<EntityGeometry> m_published_entity_geometry;
    struct GeometryIndexEntry {
        QRectF bounds; // Includes the model-space round pen envelope.
        std::size_t entity_index{};
        double cosmetic_pixels{};
        double symbol_metres{};
        double paper_mm{};
    };
    struct GeometryIndexNode {
        QRectF bounds;
        double cosmetic_pixels{};
        double symbol_metres{};
        double paper_mm{};
        std::size_t first{};
        std::size_t count{}; // Nonzero only for leaves.
        std::size_t left{};
        std::size_t right{};
    };
    // Owned input replacement, never IDs/count/revision, defines index identity.
    // Selection changes do not alter bounds; selected entries bypass the query.
    mutable bool m_published_geometry_index_ready{};
    mutable std::vector<GeometryIndexEntry> m_published_geometry_index_entries;
    mutable std::vector<GeometryIndexNode> m_published_geometry_index_nodes;
    mutable std::vector<std::size_t> m_published_geometry_index_fallback;
    struct LocalSnapIndexEntry {
        QRectF bounds; // Actual endpoint or complete baseline support, never paint bounds.
        LocalSnapTarget target;
    };
    struct LocalSnapIndexNode {
        QRectF bounds;
        std::size_t first{};
        std::size_t count{}; // Nonzero only for leaves.
        std::size_t left{};
        std::size_t right{};
    };
    // Model-space target identity survives view/selection changes; every owned
    // setEntities replacement invalidates it, even identical IDs/revisions/count.
    mutable bool m_local_snap_index_ready{};
    mutable std::vector<LocalSnapIndexEntry> m_local_snap_index_entries;
    mutable std::vector<LocalSnapIndexNode> m_local_snap_index_nodes;
    mutable std::vector<LocalSnapTarget> m_local_snap_index_fallback;
    struct HitIndexEntry {
        QRectF bounds; // Exact pick strokes/symbol footprint and interior controls.
        std::size_t entity_index{};
        double cosmetic_pixels{};
        double symbol_metres{};
        double paper_mm{};
    };
    struct HitIndexNode {
        QRectF bounds;
        double cosmetic_pixels{};
        double symbol_metres{};
        double paper_mm{};
        std::size_t first{};
        std::size_t count{}; // Nonzero only for leaves.
        std::size_t left{};
        std::size_t right{};
    };
    // Picking has its own envelope: paint bounds omit interaction-only spans.
    // Only owned setEntities replacement changes this retained input identity.
    mutable bool m_entity_hit_index_ready{};
    mutable std::vector<HitIndexEntry> m_entity_hit_index_entries;
    mutable std::vector<HitIndexNode> m_entity_hit_index_nodes;
    mutable std::vector<std::size_t> m_entity_hit_index_fallback;
    std::vector<CanvasLabel> m_labels;
    std::vector<CanvasEntity> m_floor_ghost_entities;
    std::vector<CanvasLabel> m_floor_ghost_labels;
    double m_floor_ghost_opacity{0.25};
    Vec2 m_floor_ghost_offset{};
    struct ContentBoundsCache {
        QByteArray metrics_key;
        bool ready{}; // Includes a committed source with no finite content.
        std::optional<std::pair<Vec2, Vec2>> bounds;
    };
    mutable ContentBoundsCache m_content_bounds_cache;
    struct OverviewGeometryCache {
        QByteArray key;
        QImage image;
        QPointF origin;
    };
    mutable OverviewGeometryCache m_overview_geometry_cache;
    struct LabelPaintLayout {
        QFont font;
        QRectF bounds;
        QRectF ink_bounds;
    };
    struct LabelHitIndexEntry {
        QRectF bounds; // Conservative model-space padded rotated rectangle.
        std::size_t label_index{};
    };
    struct LabelHitIndexNode {
        QRectF bounds;
        std::size_t first{};
        std::size_t count{};
        std::size_t left{};
        std::size_t right{};
    };
    struct LabelHitIndex {
        bool ready{};
        bool usable{}; // Unsafe published labels keep the original full loop.
        std::vector<LabelHitIndexEntry> entries;
        std::vector<LabelHitIndexNode> nodes;
    };
    struct LabelPlacementCache {
        QByteArray key;
        // A small device/layout key can reuse owned unchanged source labels.
        // Active previews continue using the complete content signature below.
        QByteArray retained_key;
        std::vector<CanvasLabel> labels;
        // Owned immutable derivatives, indexed exactly like labels. Replaced
        // with the placement key and cleared by the same setter invalidation.
        std::vector<LabelPaintLayout> paint_layouts;
        // Owned derivatives of this exact publication; no pan-dependent key.
        LabelHitIndex hit_index;
    };
    // Keep interactive picking warm while a separate output device is used.
    mutable std::array<LabelPlacementCache, 4> m_label_placement_cache;
    std::vector<CanvasLabelPresentationIdentity> m_selected_generated_labels;
    std::optional<CanvasLabelPresentationIdentity> m_generated_label_move_identity;
    std::vector<std::pair<CanvasLabelPresentationIdentity, Vec2>> m_generated_label_move_anchors;
    std::size_t m_generated_label_move_index{};
    Vec2 m_generated_label_move_anchor{};
    Vec2 m_generated_label_move_press_pointer{};
    std::optional<Vec2> m_generated_label_move_preview;
    std::uint64_t m_generated_label_move_serial{};
    bool m_generated_label_move_admitted{};
    bool m_generated_label_move_refused{};
    bool m_sketch_composition_guide_enabled{};
    std::uint64_t m_sketch_content_revision{};
    mutable std::uint64_t m_sketch_guide_revision{std::numeric_limits<std::uint64_t>::max()};
    mutable QFont m_sketch_guide_font;
    mutable std::optional<CanvasSketchContentRecording> m_sketch_guide_recording;
    std::vector<CanvasReference> m_references;
    std::vector<CanvasReference> m_move_references_preview;
    std::vector<CanvasReference> m_transform_references_preview;
    std::vector<CanvasReferenceGrid> m_reference_grids;
    mutable QHash<QString, QSharedPointer<QSvgRenderer>> m_svg_renderers;
    QString m_selection_caption;
    std::vector<Vec2> m_boundary_preview;
    std::optional<WallDraftPreview> m_wall_preview;
    std::vector<DrawingWitness> m_drawing_witnesses;
    std::optional<BoundaryDraftPreview> m_boundary_draft_preview;
    std::optional<CanvasEntity> m_component_placement_preview;
    std::vector<CanvasEntity> m_component_placement_group_entities;
    std::vector<CanvasLabel> m_component_placement_group_labels;
    std::optional<Bounds2> m_component_placement_group_crop;
    std::uint64_t m_component_placement_preview_serial{};
    bool m_component_placement_preview_pending{};
    std::optional<CanvasEntity> m_symbol_drag_preview;
    bool m_symbol_drag_active{};
    std::uint64_t m_symbol_drag_preview_serial{};
    CanvasTool m_tool{CanvasTool::select};
    QString m_empty_drawing_hint;
    bool m_grid_enabled{true};
    bool m_snap_enabled{true};
    bool m_ortho_enabled{false};
    bool m_plain_left_drag_marquee{false};
    double m_angle_snap_degrees{45.0};
    bool m_wall_snap_enabled{false};
    bool m_snap_cue_cleared{false};
    bool m_raw_point_input{false};
    Qt::KeyboardModifiers m_placement_modifiers{};
    bool m_overview_map_enabled{true};
    bool m_metric_units{false};
    QColor m_canvas_background{248, 250, 252};
    double m_scale{80.0};
    Vec2 m_view_center{0.0, 0.0};
    std::uint64_t m_navigation_generation{};
    std::optional<QPointF> m_last_mouse_position;
    bool m_panning{false};
    enum class LeftGesture {
        none, canvas_pan, object_move, generated_label_move, selection_resize, selection_rotate, selection_axis_resize,
        vertex_move, opening_width_resize, roof_opening_edit, roof_opening_group_edit, marquee, space_pan
    };
    LeftGesture m_left_gesture{LeftGesture::none};
    QPointF m_left_start;
    bool m_left_dragging{false};
    std::vector<CanvasRoofOpeningControls> m_roof_opening_controls;
    // Explicit ordinary intent is independent of visible projection flags and
    // of the host identities carried by typed child targets.
    QStringList m_selected_ids;
    std::vector<CanvasRoofOpeningTarget> m_selected_roof_openings;
    // Compatibility view: populated only for an exactly-one child cohort.
    std::optional<CanvasRoofOpeningTarget> m_selected_roof_opening;
    std::optional<CanvasRoofOpeningControls> m_roof_opening_capture;
    std::optional<CanvasRoofOpeningTarget> m_pressed_roof_opening;
    Vec2 m_roof_opening_handle{};
    Vec2 m_roof_opening_press_local{};
    double m_roof_opening_press_angle{};
    std::optional<CanvasRoofOpeningEdit> m_roof_opening_edit_preview;
    std::optional<Boundary> m_roof_opening_boundary_preview;
    std::optional<QPointF> m_roof_opening_preview_pointer;
    bool m_roof_opening_preview_fine{};
    bool m_roof_opening_edit_started{};
    bool m_roof_opening_preview_valid{};
    bool m_roof_opening_preview_pending{};
    bool m_roof_opening_preview_request_in_progress{};
    bool m_roof_opening_release_pending{};
    std::uint64_t m_roof_opening_preview_serial{};
    std::optional<std::array<double, 5>> m_roof_opening_effective_proposal;
    std::vector<CanvasRoofOpeningControls> m_roof_opening_group_capture;
    std::optional<CanvasRoofOpeningFrame> m_roof_opening_group_frame;
    std::vector<CanvasRoofOpeningControls> m_roof_opening_group_preview_controls;
    std::optional<CanvasRoofOpeningGroupEdit> m_roof_opening_group_edit;
    std::optional<Boundary> m_roof_opening_group_boundary;
    std::optional<QPointF> m_roof_opening_group_pointer;
    Vec2 m_roof_opening_group_handle{};
    Vec2 m_roof_opening_group_press_model{};
    double m_roof_opening_group_press_angle{};
    double m_roof_opening_group_press_radius{};
    Vec2 m_roof_opening_group_view_center{};
    double m_roof_opening_group_view_scale{};
    QSize m_roof_opening_group_view_size;
    qreal m_roof_opening_group_view_dpr{};
    std::uint64_t m_roof_opening_controls_generation{};
    std::uint64_t m_roof_opening_group_controls_generation{};
    std::uint64_t m_roof_opening_group_navigation_generation{};
    std::uint64_t m_roof_opening_group_serial{};
    std::optional<std::array<double, 9>> m_roof_opening_group_effective_proposal;
    bool m_roof_opening_group_fine{};
    bool m_roof_opening_group_started{};
    bool m_roof_opening_group_valid{};
    bool m_roof_opening_group_pending{};
    bool m_roof_opening_group_requesting{};
    bool m_roof_opening_group_release_pending{};
    QString m_pressed_entity;
    bool m_pressed_occupied{false};
    std::optional<CanvasLabelPresentationIdentity> m_pressed_generated_label;
    bool m_clear_selection_on_click{false};
    bool m_overlap_selection{false};
    double m_overlap_view_scale{};
    QSize m_overlap_view_size;
    qreal m_overlap_view_dpr{};
    std::uint64_t m_overlap_navigation_generation{};
    CanvasSelectionFilter m_selection_filter{CanvasSelectionFilter::all};
    QStringList m_move_ids;
    bool m_mixed_selection_rigid_transform_enabled{};
    bool m_mixed_selection_scale_enabled{};
    std::vector<CanvasRoofOpeningControls> m_mixed_selection_capture;
    std::vector<CanvasRoofOpeningControls> m_move_child_controls_preview;
    std::vector<CanvasRoofOpeningControls> m_transform_child_controls_preview;
    QStringList m_mixed_selection_ids;
    std::vector<CanvasLabelPresentationIdentity> m_mixed_selection_labels;
    std::uint64_t m_mixed_controls_generation{};
    std::uint64_t m_mixed_navigation_generation{};
    Vec2 m_mixed_view_center{};
    double m_mixed_view_scale{};
    QSize m_mixed_view_size;
    qreal m_mixed_view_dpr{};
    std::optional<Vec2> m_move_preview_delta;
    double m_move_preview_rotation_radians{};
    bool m_move_rotation_supported{};
    std::vector<CanvasEntity> m_move_entities_preview;
    // Owned preview replacements rebuild exact presentation lookup. Positions
    // preserve the first duplicate and never retain pointers into these vectors.
    EntityPresentationIndex m_move_entities_preview_index;
    std::vector<CanvasLabel> m_move_labels_preview;
    std::uint64_t m_move_preview_serial{};
    std::optional<std::array<double, 3>> m_move_effective_proposal;
    // Per-gesture identity; every ended gesture bumps it and retires tickets.
    std::uint64_t m_preview_gesture_generation{};
    // Displayed verified result per lane (its intent and serial), plus the
    // serial at or below which tickets are refused after an invalid sample.
    std::optional<CanvasPreviewDisplayState> m_move_display;
    std::optional<CanvasPreviewDisplayState> m_transform_display;
    std::optional<CanvasPreviewDisplayState> m_boundary_vertex_display;
    std::optional<CanvasPreviewDisplayState> m_opening_width_display;
    std::uint64_t m_move_display_floor{};
    std::uint64_t m_transform_display_floor{};
    std::uint64_t m_boundary_vertex_display_floor{};
    std::uint64_t m_opening_width_display_floor{};
    std::optional<Vec2> m_move_rotation_pivot;
    // Roof mouths: intent of the displayed manufactured ink.
    std::optional<CanvasRoofOpeningFrame> m_roof_opening_display_frame;
    std::optional<CanvasRoofOpeningGroupEdit> m_roof_opening_group_display_edit;
    bool m_move_preview_exact{};
    bool m_move_preview_valid{};
    bool m_move_preview_pending{};
    bool m_move_preview_request_in_progress{};
    bool m_move_release_pending{};
    // Active also for a real opening with unavailable controls: such a gesture
    // must reject instead of falling back to an invented translated opening.
    bool m_opening_move_active{};
    std::optional<CanvasOpeningWidthControls> m_opening_move_source;
    std::optional<double> m_opening_move_press_station;
    std::optional<double> m_opening_move_pointer_station;
    std::optional<Vec2> m_opening_move_original_midpoint;
    std::optional<CanvasOpeningMoveIntent> m_opening_move_preview_intent;
    std::optional<QPointF> m_move_preview_pointer;
    bool m_move_preview_fine{};
    bool m_selection_resize_enabled{};
    bool m_selection_rotate_enabled{};
    bool m_selection_axis_resize_enabled{};
    QStringList m_axis_resize_cohort_ids;
    std::optional<CanvasSelectionFrame> m_axis_resize_cohort_frame;
    std::optional<CanvasSelectionFrame> m_axis_resize_cohort_capture_frame;
    std::optional<CanvasSelectionFrame> m_axis_resize_cohort_preview_frame;
    std::uint64_t m_axis_resize_cohort_navigation_generation{};
    Vec2 m_axis_resize_cohort_view_center{};
    double m_axis_resize_cohort_view_scale{};
    QSize m_axis_resize_cohort_view_size;
    qreal m_axis_resize_cohort_view_dpr{};
    std::optional<QRectF> m_transform_frame_start;
    QPointF m_transform_center;
    QPointF m_transform_start;
    double m_transform_resize_extent{};
    Vec2 m_mixed_resize_diagonal{};
    double m_transform_scale_preview{1.0};
    double m_transform_rotation_preview{};
    std::optional<QPointF> m_transform_preview_pointer;
    bool m_transform_preview_fine{};
    SelectionHandle m_axis_handle{SelectionHandle::none};
    Vec2 m_axis_anchor{};
    double m_axis_rotation{};
    double m_axis_extent{};
    double m_axis_scale_x_preview{1.0};
    double m_axis_scale_y_preview{1.0};
    double m_transform_initial_rotation{};
    std::optional<double> m_transform_source_rotation;
    double m_transform_source_rotation_direction{1.0};
    QString m_transform_source_id;
    QStringList m_transform_group_ids;
    std::vector<CanvasEntityPresentationIdentity> m_transform_group_presentations;
    std::optional<CanvasSelectionFrame> m_transform_group_frame;
    bool m_wall_group_rotation_enabled{};
    bool m_wall_group_scale_enabled{};
    bool m_selection_controls_visible{true};
    Vec2 m_transform_pivot{};
    std::vector<CanvasEntity> m_transform_entities_preview;
    EntityPresentationIndex m_transform_entities_preview_index;
    std::vector<CanvasLabel> m_transform_labels_preview;
    std::uint64_t m_transform_preview_serial{};
    std::optional<std::array<double, 8>> m_transform_effective_proposal;
    bool m_transform_preview_exact{};
    bool m_transform_preview_valid{};
    bool m_transform_preview_pending{};
    bool m_transform_preview_request_in_progress{};
    bool m_transform_preview_completed{};
    bool m_transform_release_pending{};
    std::optional<VertexHandleHit> m_vertex_move_handle;
    std::optional<Vec2> m_vertex_move_press_pointer;
    std::optional<Vec2> m_vertex_move_preview;
    std::vector<CanvasEntity> m_boundary_vertex_entities_preview;
    EntityPresentationIndex m_boundary_vertex_entities_preview_index;
    std::vector<CanvasLabel> m_boundary_vertex_labels_preview;
    std::optional<CanvasBoundaryPreviewMetrics> m_boundary_vertex_metrics_preview;
    bool m_boundary_vertex_preview_valid{};
    bool m_boundary_vertex_preview_pending{};
    bool m_vertex_release_pending{};
    bool m_boundary_vertex_preview_request_in_progress{};
    bool m_boundary_vertex_preview_fine{};
    SnapKind m_boundary_vertex_snap_kind{SnapKind::none};
    std::uint64_t m_boundary_vertex_preview_serial{};
    std::optional<QPointF> m_boundary_vertex_preview_pointer;
    std::optional<OpeningWidthHandleHit> m_opening_width_handle;
    std::optional<double> m_opening_width_press_station;
    std::optional<double> m_opening_width_pointer_station;
    std::optional<Vec2> m_opening_width_jamb_preview;
    std::vector<CanvasEntity> m_opening_width_entities_preview;
    EntityPresentationIndex m_opening_width_entities_preview_index;
    std::vector<CanvasLabel> m_opening_width_labels_preview;
    double m_opening_width_scale_preview{1.0};
    bool m_opening_width_preview_valid{};
    bool m_opening_width_preview_pending{};
    bool m_opening_width_preview_request_in_progress{};
    std::uint64_t m_opening_width_preview_serial{};
    std::optional<QPointF> m_opening_width_preview_pointer;
    bool m_opening_width_preview_fine{};
    bool m_space_pan_armed{false};
    Qt::MouseButton m_gesture_button{Qt::NoButton};
    QPointF m_right_start;
    bool m_right_dragging{false};
    bool m_overview_dragging{false};
    std::optional<QPointF> m_selection_start;
    QPointF m_selection_end;
    bool m_selection_dragging{false};
    bool m_selection_additive{false};
    QPointF m_pan_start;
    Vec2 m_pan_view_start{};
    bool m_touch_active{false};
    int m_touch_id{-1};
    bool m_touch_navigation{false};
    struct TouchNavigation {
        std::pair<int, int> ids;
        Vec2 anchor;
        double initial_distance{};
        double initial_scale{};
    };
    std::optional<TouchNavigation> m_touch_navigation_start;
    bool m_tablet_active{false};
    Qt::MouseButton m_tablet_button{Qt::NoButton};
    QPointer<const QPointingDevice> m_tablet_device;

    std::function<void(Vec2)> m_point_clicked;
    std::function<void(Vec2, double)> m_navigation_changed;
    std::function<void(Vec2)> m_point_placement_requested;
    bool m_point_placement_uses_effective_input{};
    std::function<void(QString)> m_entity_clicked;
    std::function<void(QString)> m_entity_double_clicked;
    std::function<bool(CanvasLabelPresentationIdentity)> m_label_double_clicked;
    std::function<void(CanvasLabelPresentationIdentity, bool)> m_generated_label_selection_clicked;
    std::function<bool(CanvasLabelPresentationIdentity)> m_generated_label_move_started;
    std::function<void(CanvasLabelPresentationIdentity, Vec2, bool)> m_generated_label_moved;
    std::function<void()> m_generated_label_move_canceled;
    std::function<void(QString, bool)> m_entity_selection_clicked;
    std::function<bool(bool, QStringList)> m_overlap_selection_requested;
    std::function<bool(bool, QStringList, std::vector<CanvasRoofOpeningTarget>)>
        m_semantic_overlap_selection_requested;
    std::function<void(QStringList, bool)> m_entities_selected;
    std::function<bool(QStringList, Vec2, double)> m_entities_move_requested;
    std::function<void(QStringList)> m_entities_move_started;
    std::function<void(QStringList, Vec2)> m_entities_move_rejected;
    std::function<std::optional<std::vector<CanvasEntity>>(
        QStringList, Vec2, std::uint64_t)> m_entities_move_preview_requested;
    std::function<bool(QString, double, double)> m_entity_transform_requested;
    std::function<void(QString)> m_entity_transform_started;
    std::function<void(QStringList)> m_entities_transform_started;
    std::function<std::optional<std::vector<CanvasEntity>>(
        QStringList, double, double, Vec2, std::uint64_t)> m_entities_transform_preview_requested;
    std::function<bool(QStringList, double, double, Vec2)> m_entities_transform_requested;
    std::function<void(QString)> m_entity_edit_gesture_started;
    std::function<bool(bool)> m_interaction_admission_requested;
    std::function<bool()> m_idle_wall_selection_requested;
    std::function<bool()> m_vertex_starts_drawing_requested;
    std::function<std::optional<std::vector<CanvasEntity>>(
        QString, double, double, Vec2, std::uint64_t)> m_entity_transform_preview_requested;
    std::function<bool(QString, double, double, Vec2)> m_entity_axis_resize_requested;
    std::function<void(QStringList)> m_entities_axis_resize_started;
    std::function<std::optional<std::vector<CanvasEntity>>(
        QStringList, double, double, Vec2, std::uint64_t)> m_entities_axis_resize_preview_requested;
    std::function<bool(QStringList, double, double, Vec2)> m_entities_axis_resize_requested;
    std::function<std::optional<std::vector<CanvasEntity>>(
        QString, double, double, Vec2, std::uint64_t)> m_entity_axis_resize_preview_requested;
    std::function<std::optional<std::vector<CanvasEntity>>(
        QString, double, bool, std::uint64_t)> m_opening_width_preview_requested;
    std::function<bool(QString, double, bool, std::uint64_t)> m_opening_width_resize_requested;
    std::function<std::optional<std::vector<CanvasEntity>>(
        QString, std::size_t, double, std::uint64_t)> m_corner_window_width_preview_requested;
    std::function<bool(QString, std::size_t, double, std::uint64_t)> m_corner_window_width_resize_requested;
    std::function<bool(CanvasRoofOpeningTarget)> m_roof_opening_selection_requested;
    std::function<bool(CanvasRoofOpeningTarget, bool)> m_roof_opening_selection_clicked;
    std::function<bool(QStringList, std::vector<CanvasRoofOpeningTarget>, bool)>
        m_roof_opening_selection_marquee_requested;
    std::function<void(CanvasRoofOpeningTarget)> m_roof_opening_double_clicked;
    std::function<void(CanvasRoofOpeningTarget)> m_roof_opening_edit_started_callback;
    std::function<std::optional<Boundary>(CanvasRoofOpeningEdit, std::uint64_t)>
        m_roof_opening_preview_requested;
    std::function<bool(CanvasRoofOpeningEdit, std::uint64_t)> m_roof_opening_edit_requested;
    std::function<void()> m_roof_opening_edit_canceled;
    std::function<void(std::vector<CanvasRoofOpeningTarget>)> m_roof_opening_group_started_callback;
    std::function<std::optional<Boundary>(CanvasRoofOpeningGroupEdit, std::uint64_t)>
        m_roof_opening_group_preview_requested;
    std::function<bool(CanvasRoofOpeningGroupEdit, std::uint64_t)> m_roof_opening_group_edit_requested;
    std::function<void()> m_roof_opening_group_canceled;
    std::function<std::optional<std::vector<CanvasEntity>>(
        QString, QString, Vec2, std::uint64_t)> m_boundary_vertex_preview_requested;
    std::function<bool(QString, QString, Vec2, std::uint64_t)>
        m_boundary_vertex_move_requested;
    std::function<void(QString, double, Vec2, double)> m_symbol_dropped;
    double m_symbol_drag_preview_rotation_radians{};
    bool m_symbol_drop_rotation_supported{};
    std::function<std::optional<CanvasEntity>(const QString&, double, Vec2)>
        m_symbol_drag_preview_requested;
    std::function<bool(QString, Vec2)> m_area_class_dropped;
    std::function<void()> m_area_class_drop_rejected;
    QString m_area_class_caption;
    std::function<bool(const QString&)> m_symbol_drop_uses_raw_point;
    std::function<void(Vec2)> m_cursor_moved;
    std::function<void(Vec2, QString)> m_right_clicked;
    std::function<void(Vec2, QPoint)> m_keyboard_context_menu_requested;
    bool m_keyboard_context_menu_dispatch_active{};
    std::function<void()> m_finish_requested;
    std::function<std::optional<CanvasPendingDimensionTarget>()> m_pending_dimension_target_requested;
    std::function<void(CanvasPendingDimensionTarget, bool)> m_pending_dimension_orientation_requested;
    std::function<void(CanvasPendingDimensionTarget)> m_pending_dimension_omission_requested;
    std::optional<CanvasPendingDimensionTarget> m_pending_dimension_space_tap;
    std::function<void()> m_cancel_requested;
    std::function<void()> m_precise_input_requested;
    std::function<void()> m_bay_window_return_requested;
    std::function<void(bool)> m_witness_alignment_requested;
    std::function<void(int, int, bool)> m_directional_alignment_requested;
    std::function<bool()> m_drawing_corner_jump_requested;
    std::function<bool(int, int)> m_drawing_travel_requested;
    std::function<bool()> m_drawing_pen_up_requested;
    std::function<void()> m_auto_close_drawing_requested;
    std::function<bool(const QString&)> m_drawing_text_requested;
    std::function<void()> m_draft_undo_requested;
    std::function<void()> m_draft_redo_requested;
    std::function<bool()> m_drawing_backspace_requested;
    std::function<bool(int, int, bool)> m_selection_nudge_requested;
    std::function<bool(double)> m_tentative_bulge_adjust_requested;

    // Inline length editor (see setInlineLengthEditRequested).
    void updateInlineLengthEditorGeometry();
    void setInlineLengthEditorInvalid(const QString& message);
    void closeInlineLengthEditor();
    std::function<std::optional<QString>(CanvasLabelPresentationIdentity)> m_inline_length_resolve;
    std::function<QString(CanvasLabelPresentationIdentity, QString)> m_inline_length_commit;
    std::optional<CanvasLabelPresentationIdentity> m_inline_length_target;
    QString m_inline_length_initial_text;
    QLineEdit* m_inline_length_editor{};
    QLabel* m_inline_length_message{};
    bool m_inline_length_busy{};
};

}  // namespace sketch::desktop
