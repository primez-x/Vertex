#pragma once

#include "sketch/geometry.hpp"
#include "sketch/assembly_profile_geometry.hpp"

#include <nlohmann/json.hpp>
#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace sketch {

// Explicit SI dimensions; values are per instance, never inferred from geometry.
enum class AssemblyQuantityUnit { count, metre, square_metre, cubic_metre, kilogram };
struct AssemblyQuantityProperty {
    double value{};
    AssemblyQuantityUnit unit{AssemblyQuantityUnit::count};
    bool operator==(const AssemblyQuantityProperty&) const = default;
};
struct AssemblyMaterial {
    std::string id;
    std::string name;
    // Optional opaque surface color, encoded as #RRGGBB in sRGB.
    std::optional<std::string> color_srgb;
    bool operator==(const AssemblyMaterial&) const = default;
};
struct AssemblyPoint3 {
    double x{}, y{}, z{};
    bool operator==(const AssemblyPoint3&) const = default;
};
// Optional local Y reflection, positive XY scale, yaw about local Z,
// then translation in parent metres. Z scale is scale * vertical_scale.
struct AssemblyTransform {
    AssemblyPoint3 translation_m{};
    double rotation_radians{};
    double scale{1.0};
    bool mirrored_y{false};
    // Appended for aggregate compatibility; 1 retains uniform scaling.
    double vertical_scale{1.0};
    bool operator==(const AssemblyTransform&) const = default;
};
struct AssemblyRotationComponents {
    double cosine{}, sine{};
};
// Exact axis-aligned turns; other finite angles retain ordinary trigonometry.
[[nodiscard]] AssemblyRotationComponents assembly_rotation_components(double radians);
[[nodiscard]] AssemblyPoint3 transform_assembly_point(AssemblyPoint3 point, const AssemblyTransform& transform);
[[nodiscard]] AssemblyTransform compose_assembly_transform(const AssemblyTransform& parent, const AssemblyTransform& local);
// F*G*F^-1 for an orientation-preserving rigid frame F (unit XY/Z scales).
// Difference-origin arithmetic retains small moves at distant frame origins.
[[nodiscard]] AssemblyTransform conjugate_assembly_transform_through_rigid_frame(
    const AssemblyTransform& operation, const AssemblyTransform& frame);
// Authored local identities in boundary order. vertex_ids[i] identifies the
// start of segment_ids[i]; closed-ring geometry is validated separately.
// Redraw requires an explicit identity assignment/remap, never count matching.
struct AssemblyProfileRingIdentity {
    std::string ring_id;
    std::vector<std::string> segment_ids;
    std::vector<std::string> vertex_ids;
    bool operator==(const AssemblyProfileRingIdentity&) const = default;
};
struct AssemblyProfileTopology {
    AssemblyProfileRingIdentity outer;
    std::vector<AssemblyProfileRingIdentity> holes;
    bool operator==(const AssemblyProfileTopology&) const = default;
};
struct AssemblyProfile {
    std::string id;
    Boundary outer;
    std::vector<Boundary> holes;
    double elevation_m{};
    double height_m{};
    std::optional<std::string> material_slot;
    // Appended for aggregate compatibility. Anonymous historical geometry
    // retains its exact six-field wire; identified profiles use explicit v2.
    std::optional<AssemblyProfileTopology> topology;
    // Exact effective XY geometry; source circular rings remain authoritative.
    // Absent maps retain historical equality and wire semantics.
    std::optional<AssemblyProfilePlanarAffine> planar_affine;
    bool operator==(const AssemblyProfile& other) const;
};
// Optional topology only: exact ring/segment counts and profile-local unique
// ring, segment and vertex identities; IDs are nonblank and at most 128 bytes.
// Conservative escaped JSON budgets: 1 MiB/profile, 64 MiB/collection,
// including the fixed mapped-profile envelope when present.
// Boundary closure and extrusion validity remain profile admission checks.
void validate_assembly_profile_topology(const AssemblyProfile& profile);
// Canonical profile arrays use unique IDs sorted lexically. Preflight checks
// raw shapes and segment budgets before materializing boundaries; admission
// also checks analytical rings/cutouts and finite positive extrusion volumes.
// Material slots are checked against the selected node's type on expansion.
[[nodiscard]] std::size_t preflight_assembly_profiles(const nlohmann::json& value);
[[nodiscard]] std::size_t validate_assembly_profiles(const std::vector<AssemblyProfile>& profiles);
[[nodiscard]] nlohmann::json encode_assembly_profiles(const std::vector<AssemblyProfile>& profiles);
[[nodiscard]] std::vector<AssemblyProfile> decode_assembly_profiles(const nlohmann::json& value);
struct AssemblyPart {
    std::string id;
    std::string type_id;
    AssemblyTransform transform;
    std::map<std::string, std::string> property_overrides;
    std::map<std::string, std::string> material_overrides;
    std::map<std::string, AssemblyQuantityProperty> quantity_overrides;
    bool operator==(const AssemblyPart&) const = default;
};
struct AssemblyPathOverride {
    // Stable local part identities. Empty paths are refused; root overrides
    // live on AssemblyInstance. No delimiter-encoded path identities.
    std::vector<std::string> part_path;
    std::optional<AssemblyTransform> transform;
    std::map<std::string, std::string> property_overrides;
    std::map<std::string, std::string> material_overrides;
    std::map<std::string, AssemblyQuantityProperty> quantity_overrides;
    // Replaces only this node's own profiles; empty suppresses them, nullopt
    // follows the shared type. Parts and declarations remain type-owned.
    std::optional<std::vector<AssemblyProfile>> profile_overrides;
    bool operator==(const AssemblyPathOverride&) const = default;
};
struct AssemblyType {
    std::string id;
    std::string name;
    std::map<std::string, std::string> properties;
    // Named material slots reference the model's material catalog.
    std::map<std::string, std::string> materials;
    std::map<std::string, AssemblyQuantityProperty> quantities;
    std::vector<AssemblyProfile> profiles;
    std::vector<AssemblyPart> parts;
    bool operator==(const AssemblyType&) const = default;
};
// Optional placement binds an instance to an existing document geometry
// object.  The host remains the source of geometric truth; the placement is a
// deterministic transform used for repeated assembly previews and takeoffs.
struct AssemblyPlacement {
    std::string host_entity_id;
    Vec2 translation_m{};
    double rotation_radians{};
    double scale{1.0};
    bool mirrored_y{false};
    // Appended for existing aggregate callers; legacy placements default to Z=0.
    double translation_z_m{};
    // Positive multiplier relative to scale, independent of XY yaw/reflection.
    double vertical_scale{1.0};
    bool operator==(const AssemblyPlacement& other) const noexcept {
        return host_entity_id == other.host_entity_id &&
               translation_m.x == other.translation_m.x &&
               translation_m.y == other.translation_m.y &&
               rotation_radians == other.rotation_radians &&
               scale == other.scale && mirrored_y == other.mirrored_y &&
               translation_z_m == other.translation_z_m &&
               vertical_scale == other.vertical_scale;
    }
};
// Retains the source host identity. If its geometry also follows G, conjugate
// the placement as G*A*G^-1; otherwise compose G*A (type-owned profiles).
[[nodiscard]] AssemblyPlacement transform_assembly_placement(const AssemblyPlacement& source,
    const AssemblyTransform& world_transform, bool host_geometry_transformed);
// Patch actual hosted catalog instances without reconstructing saved definitions,
// overrides or unchanged numeric representations. Unknown/unhosted IDs fail.
// Preserve untouched rows through a row-local v7 upgrade when requested;
// existing v8 catalogs retain their geometry dialect.
[[nodiscard]] nlohmann::json transform_hosted_assembly_model(const nlohmann::json& actual_model,
    const std::map<std::string, AssemblyTransform, std::less<>>& instance_transforms,
    bool preserve_untouched_rows = false);
// Compose independently derived changes to disjoint existing hosted rows.
// Definitions, row identities/order and unmodified numeric representations
// remain exact; only an existing dialect or a row-local v7 upgrade is admitted.
// Overlapping changes, appended/removed rows and arbitrary catalog edits fail.
[[nodiscard]] nlohmann::json merge_disjoint_hosted_assembly_models(
    const nlohmann::json& actual_model, const nlohmann::json& accumulated_model,
    const nlohmann::json& incoming_model);
// Compose independently replayed, disjoint hosted directional contributions.
// Unlike the historical placement-only helper, this explicit authority admits
// node-local mapped geometry and a row-local v9 promotion. Catalog definitions,
// quantity/material/property overrides and source profile topology remain
// unchanged. Each row admits either geometry-only deformation with unchanged
// poses or a separately replayed historical placement-only consequence; it
// cannot borrow both authorities. A previously borrowed host may acquire one
// anonymous root profile; its actual host geometry must be proved by the caller's
// complete typed slab replay. This helper supplies composition, not that proof.
// Final dialect follows the actual catalog and admitted changed rows, never an
// unneeded incoming promotion left behind by filtered baseline contributions.
[[nodiscard]] nlohmann::json merge_disjoint_directionally_resized_hosted_assembly_models(
    const nlohmann::json& actual_model, const nlohmann::json& accumulated_model,
    const nlohmann::json& incoming_model);
// Retain an existing XYZ/vertical placement dialect after canonical edits or
// catalog closure, supplying only its required envelope fields. Saved v7/v8/v9
// keep row-local envelopes and unchanged raw data without adding defaults;
// geometry edits retain or promote v8/v9 and never downconvert them.
[[nodiscard]] nlohmann::json retain_assembly_catalog_dialect(
    const nlohmann::json& actual_model, nlohmann::json generated_model);
struct AssemblyInstance {
    std::string id;
    std::string type_id;
    std::map<std::string, std::string> property_overrides;
    std::map<std::string, std::string> material_overrides;
    std::map<std::string, AssemblyQuantityProperty> quantity_overrides;
    std::optional<AssemblyPlacement> placement;
    // Independent world placement; mutually exclusive with legacy host placement.
    std::optional<AssemblyTransform> root_transform;
    std::vector<AssemblyPathOverride> nested_overrides;
    // Appended for aggregate compatibility. Applies only to the root node.
    std::optional<std::vector<AssemblyProfile>> profile_overrides;
    bool operator==(const AssemblyInstance&) const = default;
};
// Strict independent-instance codec (v1 uniform, v2 vertical scaling, v3
// optional node geometry, v4 mapped profiles). Embedded catalog instances use
// V1-V9; V9 retains V8 row-local geometry envelopes and adds mapped profiles.
[[nodiscard]] nlohmann::json encode_assembly_instance(const AssemblyInstance& instance);
[[nodiscard]] AssemblyInstance decode_assembly_instance(const nlohmann::json& value);
struct AssemblyExpansionBudget;
// Reserve raw override validation in the same ledger as subsequent expansion.
// The caller's budget is committed only after the complete decode succeeds.
[[nodiscard]] AssemblyInstance decode_assembly_instance(const nlohmann::json& value,
    AssemblyExpansionBudget& budget);
[[nodiscard]] nlohmann::json encode_assembly_transform(const AssemblyTransform& transform);
[[nodiscard]] AssemblyTransform decode_assembly_transform(const nlohmann::json& value);
struct ResolvedAssembly {
    std::string instance_id;
    std::string type_id;
    std::map<std::string, std::string> properties;
    std::map<std::string, std::string> materials;
    std::map<std::string, AssemblyQuantityProperty> quantities;
    bool operator==(const ResolvedAssembly&) const = default;
};
struct AssemblyExpandedNode {
    std::vector<std::string> part_path;
    std::string type_id;
    AssemblyTransform transform;
    std::map<std::string, std::string> properties;
    std::map<std::string, std::string> materials;
    std::map<std::string, AssemblyQuantityProperty> quantities;
    // Explicit source overrides survive even when equal to defaults.
    std::optional<AssemblyPart> source_part;
    std::optional<AssemblyPathOverride> path_override;
};
struct AssemblyExpandedProfile {
    std::vector<std::string> part_path;
    std::string type_id;
    AssemblyProfile profile;
    AssemblyTransform transform;
    std::optional<std::string> material_id;
    double volume_m3{};
};
struct AssemblyQuantityKey {
    std::string name;
    AssemblyQuantityUnit unit{};
    bool operator==(const AssemblyQuantityKey&) const = default;
    bool operator<(const AssemblyQuantityKey& other) const noexcept {
        return name < other.name || (name == other.name && unit < other.unit);
    }
};
struct AssemblyExpansion {
    AssemblyInstance source_instance;
    std::vector<AssemblyExpandedNode> nodes;
    std::vector<AssemblyExpandedProfile> profiles;
    // Authored totals are never scaled from geometry. Each node contributes
    // its explicit declarations; each owned profile contributes volume once.
    std::map<AssemblyQuantityKey, double> declared_quantities;
    std::map<std::string, double> material_volumes_m3;
    double volume_m3{};
};
struct AssemblyTypeUpdateImpact {
    std::string instance_id;
    ResolvedAssembly before;
    ResolvedAssembly after;
    // Retains provenance even for overrides equal to the previous default.
    AssemblyInstance retained_overrides;
    AssemblyExpansion before_expansion;
    AssemblyExpansion after_expansion;
};
// Pass one budget across all catalog and independent document instances. Consumption is
// committed only on success. Limits may be lowered, never raised above caps.
struct AssemblyExpansionBudget {
    std::size_t max_nodes{4096};
    std::size_t max_profile_segments{262144};
    std::size_t consumed_nodes{};
    std::size_t consumed_profile_segments{};
    // Running authored/computed totals across every successful expansion.
    std::map<AssemblyQuantityKey, double> declared_quantities;
    std::map<std::string, double> material_volumes_m3;
    double volume_m3{};
    // Appended for aggregate compatibility. Mapped analytical validation is
    // charged for raw decode, override admission and every effective visit.
    // Historical profiles without a planar map retain their original limits.
    std::size_t max_mapped_profile_work{67108864};
    std::size_t consumed_mapped_profile_work{};
};

// Detached immutable semantic state. Retain the previous model for undo.
class AssemblyModel final {
public:
    [[nodiscard]] static AssemblyModel create(std::vector<AssemblyMaterial> materials,
        std::vector<AssemblyType> types, std::vector<AssemblyInstance> instances);
    [[nodiscard]] static AssemblyModel from_json(const nlohmann::json& value);
    [[nodiscard]] nlohmann::json to_json() const;
    [[nodiscard]] const std::vector<AssemblyMaterial>& materials() const noexcept { return materials_; }
    [[nodiscard]] const std::vector<AssemblyType>& types() const noexcept { return types_; }
    [[nodiscard]] const std::vector<AssemblyInstance>& instances() const noexcept { return instances_; }
    [[nodiscard]] ResolvedAssembly resolve(const std::string& instance_id) const;
    [[nodiscard]] AssemblyExpansion expand(const std::string& instance_id) const;
    [[nodiscard]] AssemblyExpansion expand(const AssemblyInstance& instance,
        AssemblyExpansionBudget& budget) const;
    // Full replacement; removed overridden keys and changed overridden dimensions fail.
    [[nodiscard]] AssemblyModel with_type(AssemblyType replacement) const;
    [[nodiscard]] AssemblyModel with_instance(AssemblyInstance replacement) const;
    // Refuses direct/indirect references from parts and root instances.
    [[nodiscard]] AssemblyModel without_type(const std::string& type_id) const;
    // Includes every instance referencing this type, sorted by ID, even if unchanged.
    [[nodiscard]] std::vector<AssemblyTypeUpdateImpact> preview_type_update(AssemblyType replacement) const;
private:
    AssemblyModel() = default;
    std::vector<AssemblyMaterial> materials_;
    std::vector<AssemblyType> types_;
    std::vector<AssemblyInstance> instances_;
};

inline constexpr int kMaximumAssemblySchemaVersion = 9;

[[nodiscard]] inline bool is_supported_assembly_schema(std::string_view schema) noexcept {
    constexpr std::string_view prefix = "sketch.assemblies.v";
    if (!schema.starts_with(prefix) || schema.size() <= prefix.size()) return false;
    int version = 0;
    for (const char ch : schema.substr(prefix.size())) {
        if (ch < '0' || ch > '9') return false;
        version = version * 10 + (ch - '0');
        if (version > kMaximumAssemblySchemaVersion) return false;
    }
    return version >= 1 && version <= kMaximumAssemblySchemaVersion;
}

[[nodiscard]] inline bool has_supported_assembly_schema(const nlohmann::json& model) noexcept {
    if (!model.is_object()) return false;
    const auto found = model.find("schema");
    return found != model.end() && found->is_string() &&
           is_supported_assembly_schema(found->get_ref<const std::string&>());
}

} // namespace sketch
