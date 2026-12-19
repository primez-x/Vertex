#include "support/detached_document_snapshot.hpp"
#include "sketch/document.hpp"
#include "sketch/document_digest.hpp"
#include "sketch/boundary_receipt.hpp"
#include "sketch/boundary_dimension.hpp"
#include "sketch/constraint_entity.hpp"
#include "sketch/constraint_wall_edit.hpp"
#include "sketch/assembly_model.hpp"
#include "sketch/model_phases.hpp"
#include "sketch/room_relationships.hpp"
#include "sketch/vertical_levels.hpp"
#include "sketch/vertical_level_document_adapter.hpp"
#include "sketch/reference_grid.hpp"
#include "sketch/terrain_surface.hpp"
#include "support/noninteractive_errors.hpp"

#include <algorithm>
#include <cstdlib>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

using sketch::ApplyEntityChanges;
using sketch::AssemblyModel;
using sketch::AssemblyType;
using sketch::AssemblyInstance;
using sketch::AssemblyPlacement;
using sketch::Asset;
using sketch::AssetChange;
using sketch::Document;
using sketch::DocumentError;
using sketch::DocumentErrorCode;
using sketch::Entity;
using sketch::EntityChange;
using sketch::NameRevision;

[[noreturn]] void fail(std::string_view message) {
    std::cerr << "document_tests: " << message << '\n';
    std::exit(1);
}

void require(bool condition, std::string_view message) {
    if (!condition) {
        fail(message);
    }
}

template <typename Function>
void require_error(Function&& function, DocumentErrorCode code, std::string_view message) {
    try {
        function();
    } catch (const DocumentError& error) {
        if (error.code() == code) {
            return;
        }
        std::cerr << "document_tests: " << message << ": wrong error code\n";
        std::exit(1);
    }
    fail(message);
}

Entity entity(std::string id, std::string type, nlohmann::json properties = nlohmann::json::object(),
              bool required = false, nlohmann::json extensions = nlohmann::json::object()) {
    return Entity{std::move(id), std::move(type), std::move(properties), required,
                  std::move(extensions)};
}

void test_compound_change_is_atomic_and_references_are_checked() {
    auto document = Document::create();
    const auto r1 = document.apply(ApplyEntityChanges{
        .expected_revision = 0,
        .entity_changes = {EntityChange::upsert(entity("property-1", "property"))},
        .message = "property",
    });
    require(r1 == 1, "first command should create revision one");

    const auto before = document.snapshot();
    require_error(
        [&] {
            document.apply(ApplyEntityChanges{
                .expected_revision = 1,
                .entity_changes = {
                    EntityChange::erase("property-1"),
                    EntityChange::upsert(entity(
                        "wall-1", "wall", {{"floor_id", "missing-floor"}, {"height_m", 2.4}})),
                },
                .message = "invalid compound command",
            });
        },
        DocumentErrorCode::dangling_reference,
        "a dangling reference should reject the complete command");

    const auto after = document.snapshot();
    require(after.revision() == before.revision(), "a rejected command must not advance revision");
    require(after.entities() == before.entities(), "a rejected command must not partially delete");
}

void test_stale_revision_is_rejected() {
    auto document = Document::create();
    document.apply(ApplyEntityChanges{
        .expected_revision = 0,
        .entity_changes = {EntityChange::upsert(entity("property-1", "property"))},
    });
    require_error(
        [&] {
            document.apply(ApplyEntityChanges{
                .expected_revision = 0,
                .entity_changes = {EntityChange::upsert(entity("building-1", "building"))},
            });
        },
        DocumentErrorCode::stale_revision,
        "a command based on stale state should fail");
    require(document.revision() == 1, "stale command must not advance revision");
}

void test_undo_redo_and_branch_history_are_preserved() {
    auto document = Document::create();
    document.apply(ApplyEntityChanges{
        .expected_revision = 0,
        .entity_changes = {EntityChange::upsert(entity("property-1", "property"))},
    });
    document.apply(ApplyEntityChanges{
        .expected_revision = 1,
        .entity_changes = {EntityChange::upsert(
            entity("building-old", "building", {{"property_id", "property-1"}}))},
    });
    document.apply(NameRevision{.expected_revision = 2, .name = "old branch"});
    const auto named_old_revision = document.revision();

    const auto undo_revision = document.undo(named_old_revision);
    require(undo_revision > named_old_revision, "undo must create a monotonic revision");
    require(document.can_redo(), "undo should make redo available");
    const auto redo_revision = document.redo(undo_revision);
    require(redo_revision > undo_revision, "redo must create a monotonic revision");
    require(document.snapshot().entities().contains("building-old"),
            "redo should restore the exact prior state");

    const auto second_undo = document.undo(redo_revision);
    document.apply(ApplyEntityChanges{
        .expected_revision = second_undo,
        .entity_changes = {EntityChange::upsert(
            entity("building-new", "building", {{"property_id", "property-1"}}))},
        .message = "new branch",
    });

    const auto snapshot = document.snapshot();
    require(!document.can_redo(), "editing after undo should clear the navigation redo stack");
    require(snapshot.named_revisions().at("old branch") == named_old_revision,
            "a named revision on the abandoned branch must remain addressable");
    bool found_old_revision = false;
    for (const auto& revision : snapshot.history()) {
        found_old_revision = found_old_revision || revision.revision == named_old_revision;
    }
    require(found_old_revision, "branching must not discard old history records");
}

void test_snapshots_are_immutable_copies_and_saved_revision_can_lag_head() {
    auto document = Document::create();
    document.apply(ApplyEntityChanges{
        .expected_revision = 0,
        .entity_changes = {EntityChange::upsert(entity("label-1", "label", {{"text", "before"}}))},
    });
    const auto snapshot_at_one = document.snapshot();
    document.apply(ApplyEntityChanges{
        .expected_revision = 1,
        .entity_changes = {EntityChange::upsert(entity("label-1", "label", {{"text", "after"}}))},
    });
    document.mark_saved(1);

    require(snapshot_at_one.revision() == 1, "captured snapshot revision should not move");
    require(snapshot_at_one.entities().at("label-1").properties.at("text") == "before",
            "captured snapshot state should not be mutated by later edits");
    require(document.revision() == 2 && document.dirty(),
            "saving an older snapshot must leave a newer head dirty");
    require(document.saved_revision() == 1, "saved revision should identify the persisted snapshot");
}

void test_unknown_optional_data_is_preserved_and_unknown_required_is_read_only() {
    const auto optional = entity(
        "future-1", "future_widget",
        {{"opaque", {1, "two", true}}, {"vendor_blob", {{"n", 1844674407370955161ULL}}}}, false,
        {{"vendor_extension", {{"ordered", nlohmann::json::array({"a", "b"})}}}});
    auto document = Document::create({optional});
    document.apply(ApplyEntityChanges{
        .expected_revision = 0,
        .entity_changes = {EntityChange::upsert(entity("label-1", "label", {{"text", "known"}}))},
    });
    const auto edited_snapshot = document.snapshot();
    const auto& preserved = edited_snapshot.entities().at("future-1");
    require(preserved == optional, "unknown optional entity and fields must survive unrelated edits");

    auto required_document = Document::create(
        {entity("future-required", "future_widget", nlohmann::json::object(), true)});
    require(!required_document.is_editable(), "an unknown required entity should force read-only mode");
    require(!required_document.read_only_reason().empty(), "read-only mode should explain the blocker");
    require_error(
        [&] {
            required_document.apply(ApplyEntityChanges{
                .expected_revision = 0,
                .entity_changes = {EntityChange::upsert(entity("label-1", "label"))},
            });
        },
        DocumentErrorCode::read_only,
        "unsafe editing must be blocked for unknown required data");
}

void test_duplicate_changes_fail_without_state_mutation() {
    auto document = Document::create();
    require_error(
        [&] {
            document.apply(ApplyEntityChanges{
                .expected_revision = 0,
                .entity_changes = {
                    EntityChange::upsert(entity("wall-1", "wall")),
                    EntityChange::erase("wall-1"),
                },
            });
        },
        DocumentErrorCode::duplicate_change,
        "two operations for one entity in a command should be rejected");
    require(document.revision() == 0 && document.snapshot().entities().empty(),
            "duplicate change rejection should be atomic");
}

void test_non_finite_json_number_rolls_back_compound_command() {
    auto document = Document::create();
    document.apply(ApplyEntityChanges{
        .expected_revision = 0,
        .entity_changes = {EntityChange::upsert(entity("property-1", "property"))},
    });
    require_error(
        [&] {
            document.apply(ApplyEntityChanges{
                .expected_revision = 1,
                .entity_changes = {
                    EntityChange::erase("property-1"),
                    EntityChange::upsert(entity(
                        "label-1", "label",
                        {{"position_m", {std::numeric_limits<double>::quiet_NaN(), 2.0}}}))},
            });
        },
        DocumentErrorCode::invalid_entity,
        "NaN must be rejected before JSON encoding silently converts it to null");
    require(document.revision() == 1 && document.snapshot().entities().contains("property-1"),
            "non-finite JSON rejection should roll back the complete command");
}

void test_canonical_reference_fields_enforce_target_type() {
    auto document = Document::create();
    document.apply(ApplyEntityChanges{
        .expected_revision = 0,
        .entity_changes = {EntityChange::upsert(entity("property-1", "property"))},
    });
    require_error(
        [&] {
            document.apply(ApplyEntityChanges{
                .expected_revision = 1,
                .entity_changes = {EntityChange::upsert(
                    entity("wall-1", "wall", {{"floor_id", "property-1"}}))},
            });
        },
        DocumentErrorCode::invalid_entity,
        "floor_id should reject an existing entity of the wrong semantic type");
    require(document.revision() == 1, "reference type failure must not advance revision");
}

void test_asset_id_is_not_misclassified_as_an_entity_reference() {
    auto document = Document::create();
    document.apply(ApplyEntityChanges{
        .expected_revision = 0,
        .entity_changes = {EntityChange::upsert(
            entity("label-1", "label", {{"asset_id", "photo-1"}}))},
        .asset_changes = {AssetChange::upsert(
            Asset::create("photo-1", "image/png", {std::byte{0x01}}))},
    });
    require(document.snapshot().assets().contains("photo-1"),
            "asset reference should be accepted when the asset exists in the same command");
    document.apply(ApplyEntityChanges{
        .expected_revision = 1,
        .entity_changes = {EntityChange::upsert(
            entity("reference-1", "reference_asset",
                   {{"asset_id", "photo-1"}, {"render_asset_id", "preview-1"}}))},
        .asset_changes = {AssetChange::upsert(
            Asset::create("preview-1", "image/png", {std::byte{0x02}}))},
    });
    require(document.snapshot().entities().at("reference-1").properties.at("render_asset_id") ==
                "preview-1",
            "reference render_asset_id should be validated as an asset reference");
}

void test_asset_references_are_structurally_validated_atomically() {
    auto document = Document::create();
    require_error(
        [&] {
            document.apply(ApplyEntityChanges{
                .expected_revision = 0,
                .entity_changes = {EntityChange::upsert(
                    entity("label-1", "label", {{"asset_id", "missing-photo"}}))},
            });
        },
        DocumentErrorCode::dangling_reference,
        "a missing asset_id should reject the command");

    document.apply(ApplyEntityChanges{
        .expected_revision = 0,
        .entity_changes = {EntityChange::upsert(
            entity("label-1", "label", {{"asset_ids", {"photo-1"}}}))},
        .asset_changes = {AssetChange::upsert(
            Asset::create("photo-1", "image/png", {std::byte{0x01}}))},
    });
    require_error(
        [&] {
            document.apply(ApplyEntityChanges{
                .expected_revision = 1,
                .asset_changes = {AssetChange::erase("photo-1")},
            });
        },
        DocumentErrorCode::dangling_reference,
        "deleting an asset still referenced by an entity should fail");
    require(document.revision() == 1 && document.snapshot().assets().contains("photo-1"),
            "rejected asset deletion should preserve revision and bytes");
}

void test_persisted_string_bounds_are_enforced_before_mutation() {
    auto document = Document::create();
    require_error(
        [&] {
            document.apply(ApplyEntityChanges{
                .expected_revision = 0,
                .message = std::string(1025, 'm'),
            });
        },
        DocumentErrorCode::invalid_entity,
        "an action message too large to reopen must be rejected before commit");
    require_error(
        [&] {
            document.apply(ApplyEntityChanges{
                .expected_revision = 0,
                .message = std::string("bad\0message", 11),
            });
        },
        DocumentErrorCode::invalid_entity,
        "an embedded NUL action message must be rejected before commit");
    require_error(
        [&] {
            document.apply(NameRevision{
                .expected_revision = 0,
                .name = std::string("bad\xC3\x28", 5),
            });
        },
        DocumentErrorCode::duplicate_revision_name,
        "invalid UTF-8 revision names must be rejected before commit");
    require_error(
        [&] {
            document.apply(ApplyEntityChanges{
                .expected_revision = 0,
                .asset_changes = {AssetChange::upsert(
                    Asset::create("asset-1", std::string("image/\xC3\x28", 8),
                                  {std::byte{0x01}}))},
            });
        },
        DocumentErrorCode::invalid_asset,
        "invalid UTF-8 media types must be rejected before commit");
    require(document.revision() == 0, "invalid persisted strings must not mutate history");
}

void test_current_architecture_types_and_boundary_links_are_structurally_validated() {
    for (const auto type : {"measurement_boundary", "room_boundary", "column", "beam", "railing", "slab"}) {
        require(sketch::is_known_entity_type(type),
                "current architecture entities must be recognized semantic types");
    }

    auto document = Document::create();
    document.apply(ApplyEntityChanges{
        .expected_revision = 0,
        .entity_changes = {
            EntityChange::upsert(entity("floor-1", "floor")),
            EntityChange::upsert(entity("layer-1", "layer")),
            EntityChange::upsert(entity(
                "measure-1", "measurement_boundary",
                {{"floor_id", "floor-1"}, {"layer_id", "layer-1"}})),
            EntityChange::upsert(entity(
                "room-edge-1", "room_boundary",
                {{"floor_id", "floor-1"}, {"layer_id", "layer-1"}})),
        },
    });
    require_error(
        [&] {
            document.apply(ApplyEntityChanges{
                .expected_revision = 1,
                .entity_changes = {EntityChange::erase("floor-1")},
            });
        },
        DocumentErrorCode::dangling_reference,
        "measurement and room boundaries must prevent deletion of their floor");
    require_error(
        [&] {
            document.apply(ApplyEntityChanges{
                .expected_revision = 1,
                .entity_changes = {EntityChange::erase("layer-1")},
            });
        },
        DocumentErrorCode::dangling_reference,
        "measurement and room boundaries must prevent deletion of their layer");

    document.apply(ApplyEntityChanges{
        .expected_revision = 1,
        .entity_changes = {
            EntityChange::upsert(entity("column-1", "column", {{"floor_id", "floor-1"}})),
            EntityChange::upsert(entity(
                "beam-1", "beam",
                {{"floor_id", "floor-1"}, {"column_id", "column-1"}})),
            EntityChange::upsert(entity(
                "railing-1", "railing",
                {{"floor_id", "floor-1"}})),
        },
    });
    require_error(
        [&] {
            document.apply(ApplyEntityChanges{
                .expected_revision = 2,
                .entity_changes = {EntityChange::upsert(
                    entity("label-typed", "label", {{"beam_id", "column-1"}}))},
            });
        },
        DocumentErrorCode::invalid_entity,
        "beam_id must reject an existing column target");
    require_error(
        [&] {
            document.apply(ApplyEntityChanges{
                .expected_revision = 2,
                .entity_changes = {EntityChange::upsert(
                    entity("label-railing-typed", "label", {{"railing_id", "column-1"}}))},
            });
        },
        DocumentErrorCode::invalid_entity,
        "railing_id must reject an existing column target");
    require(document.revision() == 2,
            "architecture reference failures must not advance the revision");

    auto surface_document = Document::create({
        entity("floor-surface", "floor"),
        entity("layer-surface", "layer"),
        entity("surface-floor", "slab", {{"floor_id", "floor-surface"},
                                             {"layer_id", "layer-surface"},
                                             {"element_kind", "floor"}}),
    });
    require(surface_document.snapshot().entities().at("surface-floor").properties
                    .at("element_kind") == "floor",
            "semantic floor surfaces should retain their element kind");
    const auto surface_revision = surface_document.revision();
    auto invalid_surface = surface_document.snapshot().entities().at("surface-floor");
    invalid_surface.properties.at("element_kind") = "roof";
    require_error(
        [&] {
            surface_document.apply(ApplyEntityChanges{
                .expected_revision = surface_revision,
                .entity_changes = {EntityChange::upsert(std::move(invalid_surface))},
            });
        },
        DocumentErrorCode::invalid_entity,
        "slab element kinds must be restricted to the supported horizontal assemblies");
    require(surface_document.revision() == surface_revision,
            "an invalid slab element kind must not advance the revision");
}

void test_composite_wall_layers_are_validated_at_document_boundary() {
    const auto layers = nlohmann::json::array({
        nlohmann::json{{"id", "outer"}, {"thickness_m", 0.02}},
        nlohmann::json{{"id", "core"}, {"thickness_m", 0.16},
                       {"material_assignment", {{"version", 1},
                                                   {"catalog_id", "catalog"},
                                                   {"material_id", "brick"}}}},
        nlohmann::json{{"id", "inner"}, {"thickness_m", 0.02}},
    });
    const auto catalog = entity(
        "catalog", "assembly_model",
        {{"version", 1}, {"model", AssemblyModel::create({{"brick", "Brick"}}, {}, {}).to_json()}});
    auto document = Document::create({catalog, entity(
        "wall-assembly", "wall", {{"thickness_m", 0.20}, {"layers", layers}})});
    require(document.snapshot().entities().contains("wall-assembly"),
            "a valid composite wall layer stack should be admitted by the document");
    require_error(
        [&] {
            document.apply(ApplyEntityChanges{
                .expected_revision = document.revision(),
                .entity_changes = {EntityChange::erase("catalog")},
            });
        },
        DocumentErrorCode::dangling_reference,
        "a wall layer material must retain its catalog reference");

    auto invalid = document.snapshot().entities().at("wall-assembly");
    invalid.properties["layers"][1]["thickness_m"] = 0.15;
    require_error(
        [&] {
            document.apply(ApplyEntityChanges{
                .expected_revision = document.revision(),
                .entity_changes = {EntityChange::upsert(std::move(invalid))},
            });
        },
        DocumentErrorCode::invalid_entity,
        "a composite wall whose layers do not sum to thickness must be rejected");
    require(document.revision() == 0,
            "invalid composite wall data must not advance the document revision");

    auto missing_thickness = entity("wall-no-thickness", "wall", {{"layers", layers}});
    require_error(
        [&] {
            (void)Document::create({std::move(missing_thickness)});
        },
        DocumentErrorCode::invalid_entity,
        "a composite wall must declare thickness_m for layer validation");

    auto unknown_material = document.snapshot().entities().at("wall-assembly");
    unknown_material.properties["layers"][1]["material_assignment"]["material_id"] = "missing";
    require_error(
        [&] {
            document.apply(ApplyEntityChanges{
                .expected_revision = document.revision(),
                .entity_changes = {EntityChange::upsert(std::move(unknown_material))},
            });
        },
        DocumentErrorCode::dangling_reference,
        "a wall layer material must exist in its catalog");
}

void test_embedded_architectural_models_are_validated_at_document_boundary() {
    const auto phases = sketch::ModelPhases::create({"wall-1", "railing-1"},
        {"wall-1", "railing-1"}, {}).to_json();
    auto document = Document::create({
        entity("wall-1", "wall"),
        entity("railing-1", "railing"),
        entity("phases-1", "model_phases", {{"model", phases}}),
    });
    require(document.snapshot().entities().contains("phases-1"),
            "a valid model phases entity should be admitted by the document");

    const auto revision = document.revision();
    const auto missing_entity_phases = sketch::ModelPhases::create({"wall-1", "missing-wall"},
        {"wall-1", "missing-wall"}, {}).to_json();
    require_error(
        [&] {
            document.apply(ApplyEntityChanges{
                .expected_revision = revision,
                .entity_changes = {EntityChange::upsert(
                    entity("phases-1", "model_phases", {{"model", missing_entity_phases}}))},
            });
        },
        DocumentErrorCode::dangling_reference,
        "model phases must reject entity IDs absent from the document");
    require(document.revision() == revision,
            "a rejected model phases reference must not advance the revision");

    require_error(
        [&] {
            (void)Document::create({entity("assemblies-1", "assembly_model")});
        },
        DocumentErrorCode::invalid_entity,
        "assembly model entities must carry a validated embedded model");

    const auto placed_model = AssemblyModel::create(
        {}, {AssemblyType{"panel", "Panel", {}, {}, {}}},
        {AssemblyInstance{"panel-1", "panel", {}, {}, {},
                          AssemblyPlacement{"host-wall", {1.0, 2.0}, 0.0, 1.0}}});
    require_error(
        [&] {
            (void)Document::create({entity("placed-catalog", "assembly_model",
                                            {{"model", placed_model.to_json()}})});
        },
        DocumentErrorCode::dangling_reference,
        "a placed assembly must reject a missing host geometry entity");
    const auto catalog_with_placement = entity(
        "placed-catalog", "assembly_model", {{"model", placed_model.to_json()}});
    require_error(
        [&] {
            (void)Document::create({catalog_with_placement,
                                    entity("host-wall", "property")});
        },
        DocumentErrorCode::invalid_entity,
        "a placed assembly host must be a geometry-bearing architectural entity");
    auto valid_placed = Document::create({catalog_with_placement,
                                         entity("host-wall", "wall")});
    require(valid_placed.snapshot().entities().contains("placed-catalog"),
            "a placed assembly with a valid architectural host should be admitted");

    const auto levels = sketch::VerticalLevelGraph({{"ground", 0}, {"first", 3}},
        {{"ground-first", "ground", "first"}});
    auto levels_document = Document::create({
        entity("levels-1", "vertical_levels", {{"model", nlohmann::json::parse(levels.serialize())}}),
    });
    require(levels_document.snapshot().entities().contains("levels-1"),
            "vertical level graphs should be admitted by the document boundary");
    const auto levels_revision = levels_document.revision();
    auto invalid_levels = nlohmann::json::parse(levels.serialize());
    invalid_levels.at("links")[0].at("height_m") = -1;
    require_error(
        [&] {
            levels_document.apply(ApplyEntityChanges{
                .expected_revision = levels_revision,
                .entity_changes = {EntityChange::upsert(entity(
                    "levels-1", "vertical_levels", {{"model", invalid_levels}}))},
            });
        },
        DocumentErrorCode::invalid_entity,
        "vertical level entities must reject invalid serialized links");
    require(levels_document.revision() == levels_revision,
            "a rejected vertical level graph must not advance the revision");

    const auto bound_graph = sketch::VerticalLevelGraph({{"ground", 0}, {"upper", 3}});
    auto bound_document = Document::create({
        entity("property-1", "property"),
        entity("building-1", "building", {{"property_id", "property-1"}}),
        entity("floor-1", "floor", {{"building_id", "building-1"},
                                       {"vertical_level_binding", {
                                           {"version", 1}, {"graph_id", "levels-1"},
                                           {"level_id", "ground"}}}}),
        entity("levels-1", "vertical_levels",
               {{"model", nlohmann::json::parse(bound_graph.serialize())}}),
    });
    require(bound_document.snapshot().entities().at("floor-1").properties
                    .at("vertical_level_binding").at("level_id") == "ground",
            "floors should retain a validated vertical level binding");
    const auto bound_revision = bound_document.revision();
    auto missing_level_binding = bound_document.snapshot().entities().at("floor-1");
    missing_level_binding.properties.at("vertical_level_binding").at("level_id") = "missing";
    require_error(
        [&] {
            bound_document.apply(ApplyEntityChanges{
                .expected_revision = bound_revision,
                .entity_changes = {EntityChange::upsert(std::move(missing_level_binding))},
            });
        },
        DocumentErrorCode::dangling_reference,
        "a floor binding must reject a level absent from its graph");
    require(bound_document.revision() == bound_revision,
            "a rejected floor level binding must not advance the revision");
    require_error(
        [&] {
            (void)Document::create({
                entity("property-1", "property"),
                entity("label-1", "label", {{"vertical_level_binding", {
                    {"version", 1}, {"graph_id", "levels-1"}, {"level_id", "ground"}}}}),
                entity("levels-1", "vertical_levels",
                       {{"model", nlohmann::json::parse(bound_graph.serialize())}}),
            });
        },
        DocumentErrorCode::invalid_entity,
        "only floor entities may carry a vertical level binding");

    const auto stair_properties = nlohmann::json{
        {"version", 1},
        {"form", "straight_stair_flight"},
        {"base_position_m", {0.0, 0.0, 0.0}},
        {"orientation_rad", 0.0},
        {"riser_count", 6},
        {"total_rise_m", 3.0},
        {"going_m", 0.25},
        {"width_m", 1.1},
        {"top_landing", nullptr},
        {"level_connection", {
            {"version", 1}, {"graph_id", "levels-1"},
            {"link_id", "ground-first"}, {"lower_level_id", "ground"},
            {"upper_level_id", "first"},
        }},
    };
    auto connected_stair = entity("stair-connected", "stair", stair_properties);
    auto stair_document = Document::create({
        entity("levels-1", "vertical_levels",
               {{"model", nlohmann::json::parse(levels.serialize())}}),
        connected_stair,
    });
    require(stair_document.snapshot().entities().at("stair-connected").properties
                .at("level_connection").at("link_id") == "ground-first",
            "a stair level connection should be admitted against its graph link");
    const auto stair_revision = stair_document.revision();
    auto mismatched_rise = connected_stair;
    mismatched_rise.properties["total_rise_m"] = 2.5;
    require_error(
        [&] {
            stair_document.apply(ApplyEntityChanges{
                .expected_revision = stair_revision,
                .entity_changes = {EntityChange::upsert(std::move(mismatched_rise))},
            });
        },
        DocumentErrorCode::invalid_entity,
        "a connected stair must match the graph floor-to-floor height");
    require(stair_document.revision() == stair_revision,
            "a rejected stair level-height change must not advance history");

    auto missing_link = connected_stair;
    missing_link.properties["level_connection"]["link_id"] = "missing-link";
    require_error(
        [&] {
            (void)Document::create({
                entity("levels-1", "vertical_levels",
                       {{"model", nlohmann::json::parse(levels.serialize())}}),
                std::move(missing_link),
            });
        },
        DocumentErrorCode::dangling_reference,
        "a stair level connection must reject an unknown graph link");

    const auto disconnected_levels = sketch::VerticalLevelGraph(
        {{"ground", 0}, {"first", 3}},
        {{"ground-first", "ground", "first", sketch::RelationshipState::disconnected, 3.0}});
    require_error(
        [&] {
            (void)Document::create({
                entity("levels-disconnected", "vertical_levels",
                       {{"model", nlohmann::json::parse(disconnected_levels.serialize())}}),
                entity("stair-disconnected", "stair", [&] {
                    auto value = stair_properties;
                    value["level_connection"]["graph_id"] = "levels-disconnected";
                    return value;
                }()),
            });
        },
        DocumentErrorCode::invalid_entity,
        "a stair level connection must reject a disconnected graph link");

    auto grid_document = Document::create({
        entity("grid-1", "reference_grid",
               {{"model", sketch::ReferenceGridModel{}.to_json()}}),
    });
    require(grid_document.snapshot().entities().contains("grid-1"),
            "reference grids should be admitted by the document boundary");
    const auto grid_revision = grid_document.revision();
    auto invalid_grid = grid_document.snapshot().entities().at("grid-1");
    invalid_grid.properties.at("model").at("spacing_x_m") = 0.0;
    require_error(
        [&] {
            grid_document.apply(ApplyEntityChanges{
                .expected_revision = grid_revision,
                .entity_changes = {EntityChange::upsert(std::move(invalid_grid))},
            });
        },
        DocumentErrorCode::invalid_entity,
        "reference grid entities must reject invalid model geometry");
    require(grid_document.revision() == grid_revision,
            "a rejected reference grid must not advance the revision");

    const auto terrain_model = sketch::TerrainSurface(
        "document fixture",
        {sketch::TerrainPoint{"p0", 0.0, 0.0, 100.0},
         sketch::TerrainPoint{"p1", 4.0, 0.0, 101.0},
         sketch::TerrainPoint{"p2", 0.0, 4.0, 102.0}},
        {sketch::TerrainTriangle{{0, 1, 2}}})
                                      .to_json();
    auto terrain_document = Document::create({
        entity("terrain-1", "terrain_surface", {{"model", terrain_model}}),
    });
    require(terrain_document.snapshot().entities().contains("terrain-1"),
            "terrain surfaces should be admitted by the document boundary");
    const auto terrain_revision = terrain_document.revision();
    auto invalid_terrain = terrain_document.snapshot().entities().at("terrain-1");
    invalid_terrain.properties.at("model").at("contour_interval_m") = 0.0;
    require_error(
        [&] {
            terrain_document.apply(ApplyEntityChanges{
                .expected_revision = terrain_revision,
                .entity_changes = {EntityChange::upsert(std::move(invalid_terrain))},
            });
        },
        DocumentErrorCode::invalid_entity,
        "terrain surfaces must reject invalid embedded models");
    require(terrain_document.revision() == terrain_revision,
            "a rejected terrain surface must not advance the revision");

    auto linked_terrain = entity("terrain-linked", "terrain_surface",
                                 {{"source_entity_id", "room-source"},
                                  {"model", terrain_model}});
    auto linked_document = Document::create({
        entity("room-source", "room_boundary"), std::move(linked_terrain),
    });
    const auto linked_revision = linked_document.revision();
    require_error(
        [&] {
            linked_document.apply(ApplyEntityChanges{
                .expected_revision = linked_revision,
                .entity_changes = {EntityChange::erase("room-source")},
            });
        },
        DocumentErrorCode::dangling_reference,
        "terrain source references must protect their source boundary");

    const auto relationships = sketch::RoomRelationshipSnapshot::create(
        {{"room-edge-1", sketch::RoomReferenceKind::room_boundary}}, {}).to_json();
    auto relationships_document = Document::create({
        entity("room-edge-1", "room_boundary"),
        entity("relationships-1", "room_relationships", {{"model", relationships}}),
    });
    require(relationships_document.snapshot().entities().contains("relationships-1"),
            "room relationship snapshots should be admitted when target roles match");

    const auto wrong_role = sketch::RoomRelationshipSnapshot::create(
        {{"wall-1", sketch::RoomReferenceKind::room_boundary}}, {}).to_json();
    require_error(
        [&] {
            (void)Document::create({
                entity("wall-1", "wall"),
                entity("relationships-1", "room_relationships", {{"model", wrong_role}}),
            });
        },
        DocumentErrorCode::invalid_entity,
        "room relationship references must match their declared semantic role");
}

void test_command_preview_replays_history_without_mutating_source() {
    auto document = Document::create({entity("site", "property")});
    document.apply(ApplyEntityChanges{.expected_revision = 0,
        .entity_changes = {EntityChange::upsert(entity("note", "label", {{"text", "original"}}))}});
    document.apply(NameRevision{.expected_revision = 1, .name = "named branch"});
    document.undo(document.revision());
    document.mark_saved(document.revision());
    const auto source = document.snapshot();
    const auto source_digest = sketch::document_snapshot_digest(source);
    const sketch::Command command = ApplyEntityChanges{.expected_revision = source.revision(),
        .entity_changes = {EntityChange::upsert(entity("new-note", "label", {{"text", "candidate"}}))},
        .message = "previewed compound command"};
    const auto preview = Document::preview_command(source, command);
    require(preview.entities().contains("new-note") && preview.revision() == source.revision() + 1,
            "preview must apply the real command to a private validated history");
    require(preview.history().size() == source.history().size() + 1 &&
                preview.named_revisions() == source.named_revisions(),
            "preview must retain abandoned and named history");
    require(sketch::document_snapshot_digest(document.snapshot()) == source_digest &&
                sketch::document_snapshot_digest(source) == source_digest,
            "preview must not modify source history, navigation, saved state or entities");
    document.apply(command);
    require(sketch::document_snapshot_digest(document.snapshot()) ==
                sketch::document_snapshot_digest(preview),
            "actual apply must reproduce the entire preview snapshot");
}

void test_command_preview_rejects_invalid_stale_and_read_only_sources() {
    auto document = Document::create({entity("site", "property")});
    const auto source = document.snapshot();
    const auto digest = sketch::document_snapshot_digest(source);
    require_error([&] { (void)Document::preview_command(source,
        ApplyEntityChanges{.expected_revision = 0, .entity_changes = {
            EntityChange::erase("site"),
            EntityChange::upsert(entity("building", "building", {{"property_id", "missing"}}))}}); },
        DocumentErrorCode::dangling_reference, "preview must run atomic reference validation");
    require_error([&] { (void)Document::preview_command(source,
        NameRevision{.expected_revision = 1, .name = "stale"}); },
        DocumentErrorCode::stale_revision, "preview must reject stale commands");
    require(sketch::document_snapshot_digest(source) == digest &&
                sketch::document_snapshot_digest(document.snapshot()) == digest,
            "failed preview must leave both input and live document unchanged");

    const auto read_only = Document::create({entity("future", "future_required_type", nlohmann::json::object(), true)});
    require_error([&] { (void)Document::preview_command(read_only.snapshot(),
        NameRevision{.expected_revision = 0, .name = "forbidden"}); },
        DocumentErrorCode::read_only, "preview must enforce retained read-only semantics");

    sketch::test::DetachedDocumentSnapshotFixture forged(source);
    auto& record = forged.history().front();
    record.action = "apply";
    require_error([&] { (void)Document::preview_command(forged,
        NameRevision{.expected_revision = 0, .name = "forged"}); },
        DocumentErrorCode::invalid_history, "preview must validate source history before applying");
}

void test_validated_document_fork_preserves_authority_and_isolation() {
    auto document = Document::create({entity("site", "property")});
    auto never_saved = Document::fork(document.snapshot());
    require(!never_saved.saved_revision_optional() &&
                sketch::document_snapshot_digest(never_saved.snapshot()) ==
                    sketch::document_snapshot_digest(document.snapshot()),
            "validated fork must preserve the never-saved marker and full identity");
    document.apply(ApplyEntityChanges{.expected_revision = 0, .entity_changes = {
        EntityChange::upsert(entity("note", "label", {{"text", "original"}}))}});
    document.apply(NameRevision{.expected_revision = 1, .name = "retained name"});
    document.mark_saved(document.revision());
    document.undo(document.revision());
    const auto source = document.snapshot();
    const auto source_digest = sketch::document_snapshot_digest(source);
    auto candidate = Document::fork(source);
    require(sketch::document_snapshot_digest(candidate.snapshot()) == source_digest &&
                candidate.can_undo() == document.can_undo() &&
                candidate.can_redo() && candidate.dirty(),
            "fork must preserve both navigation stacks, names and lagging saved marker");
    candidate.redo(candidate.revision());
    candidate.apply(ApplyEntityChanges{.expected_revision = candidate.revision(),
        .entity_changes = {EntityChange::upsert(entity("private-note", "label"))}});
    require(candidate.snapshot().entities().contains("private-note") &&
                sketch::document_snapshot_digest(document.snapshot()) == source_digest &&
                sketch::document_snapshot_digest(source) == source_digest,
            "editing a private candidate must leave its source and live document intact");
    sketch::test::DetachedDocumentSnapshotFixture malformed(source);
    malformed.history().front().action = "apply";
    require_error([&] { (void)Document::fork(malformed); }, DocumentErrorCode::invalid_history,
                  "fork must validate history before accepting a candidate");
    auto read_only = Document::create({entity("future", "future_required_type",
                                             nlohmann::json::object(), true)});
    auto protected_copy = Document::fork(read_only.snapshot());
    require(!protected_copy.is_editable() &&
                sketch::document_snapshot_digest(protected_copy.snapshot()) ==
                    sketch::document_snapshot_digest(read_only.snapshot()),
            "fork must preserve opaque data and its read-only protection");
    require_error([&] { protected_copy.apply(NameRevision{.expected_revision = 0, .name = "blocked"}); },
                  DocumentErrorCode::read_only, "fork must not bypass read-only edit rejection");
}

void test_session_read_only_latch_survives_navigation_and_fork() {
    auto document = Document::create({entity("site", "property")});
    document.apply(NameRevision{.expected_revision = 0, .name = "first"});
    document.apply(NameRevision{.expected_revision = 1, .name = "second"});
    const auto undo_revision = document.undo(document.revision());
    require(document.can_undo() && document.can_redo(),
            "navigation stacks should exist before applying the session read-only latch");

    document.mark_read_only("external project change");
    require(!document.is_editable() && document.read_only_reason() == "external project change",
            "session read-only state should expose its durable reason");
    const auto snapshot = document.snapshot();
    require(!snapshot.is_editable() && snapshot.read_only_reason() == "external project change",
            "session read-only state should be captured in snapshots");
    require_error([&] { (void)document.undo(undo_revision); }, DocumentErrorCode::read_only,
                  "undo must not bypass a session read-only latch");
    require_error([&] { (void)document.redo(undo_revision); }, DocumentErrorCode::read_only,
                  "redo must not bypass a session read-only latch");

    auto fork = Document::fork(snapshot);
    require(!fork.is_editable() && fork.read_only_reason() == "external project change",
            "validated forks must preserve the session read-only latch");
    require_error([&] { fork.apply(NameRevision{.expected_revision = undo_revision, .name = "blocked"}); },
                  DocumentErrorCode::read_only,
                  "a fork must not clear the session read-only latch");
}

void test_connected_stair_level_edit() {
    const sketch::VerticalLevelGraph graph({{"ground", 0}, {"first", 3}},
        {{"storey", "ground", "first"}});
    auto stair = entity("stair-1", "stair", {
        {"version", 1}, {"form", "straight_stair_flight"},
        {"base_position_m", {1.0, 2.0, 0.0}}, {"orientation_rad", 0.3},
        {"riser_count", 18}, {"total_rise_m", 3.0}, {"going_m", 0.25},
        {"width_m", 1.1}, {"top_landing", {{"depth_m", 1.0}, {"thickness_m", 0.2}}},
        {"level_connection", {{"version", 1}, {"graph_id", "levels-1"},
            {"link_id", "storey"}, {"lower_level_id", "ground"}, {"upper_level_id", "first"}}}});
    stair.properties["quantity_entries"] = {{"/total_rise_m", {{"metres", 3.0}}},
        {"/going_m", {{"metres", 0.25}}}};
    stair.extensions["vendor"] = "preserve";
    auto second = stair;
    second.id = "stair-2";
    second.properties["base_position_m"] = {5.0, 6.0, 0.0};
    auto unrelated = stair;
    unrelated.id = "stair-unrelated";
    unrelated.properties.erase("level_connection");
    auto other_graph_stair = stair;
    other_graph_stair.id = "stair-other-graph";
    other_graph_stair.properties["level_connection"]["graph_id"] = "levels-2";
    auto document = Document::create({stair, second, unrelated, other_graph_stair,
        entity("levels-2", "vertical_levels", {{"model", nlohmann::json::parse(graph.serialize())}}),
        entity("levels-1", "vertical_levels",
        {{"model", nlohmann::json::parse(graph.serialize())}})});
    const auto source = document.snapshot();
    const auto candidate = sketch::prepare_vertical_level_edit(source, "levels-1",
        graph.with_elevation("first", 3.2));
    const auto& preview = candidate.snapshot();
    require(preview.entities().at("stair-1").properties.at("total_rise_m") == 3.2,
            "connected stair rise must follow the level edit");
    require(source.entities() == document.snapshot().entities() &&
            document.revision() == source.revision(), "preview mutated source");
    require(candidate.affected_stairs() == std::vector<sketch::ConnectedStairRiseChange>{
        {"stair-1", 3.0, 3.2}, {"stair-2", 3.0, 3.2}}, "preview omitted affected stair rises");
    for (const auto* id : {"stair-1", "stair-2"}) {
        auto expected = source.entities().at(id);
        expected.properties["total_rise_m"] = 3.2;
        expected.properties["quantity_entries"].erase("/total_rise_m");
        require(preview.entities().at(id) == expected, "propagation changed unrelated stair data");
    }
    require(preview.entities().at("stair-unrelated") == unrelated, "unconnected stair changed");
    require(preview.entities().at("stair-other-graph") == other_graph_stair,
            "stair connected to another graph changed");
    const auto receipt = sketch::apply_vertical_level_edit(document, candidate);
    require(receipt.revision == source.revision() + 1 &&
            receipt.affected_stairs == candidate.affected_stairs() &&
            document.snapshot().entities() == preview.entities(), "apply did not commit the preview atomically");
    require(sketch::VerticalLevelGraph::from_json(document.snapshot().entities().at("levels-1")
        .properties.at("model")).floor_to_floor_height("storey") == 3.2, "graph did not update with stairs");
    require_error([&] { (void)sketch::apply_vertical_level_edit(document, candidate); },
        DocumentErrorCode::stale_revision, "reused candidate was accepted");
    document.undo(document.revision());
    require(document.snapshot().entities() == source.entities(), "undo did not restore graph and stairs");
    document.redo(document.revision());
    require(document.snapshot().entities() == preview.entities(), "redo did not restore graph and stairs");

    // A divergent fork can share document identity and revision with the source.
    auto left = Document::fork(source);
    auto right = Document::fork(source);
    left.apply(NameRevision{source.revision(), "left"});
    right.apply(NameRevision{source.revision(), "right"});
    const auto fork_candidate = sketch::prepare_vertical_level_edit(left.snapshot(), "levels-1",
        graph.with_elevation("first", 3.2));
    require_error([&] { (void)sketch::apply_vertical_level_edit(right, fork_candidate); },
        DocumentErrorCode::stale_revision, "same-revision divergent source was accepted");

    const auto reject_graph = [&](const sketch::VerticalLevelGraph& changed) {
        require_error([&] { (void)sketch::prepare_vertical_level_edit(source, "levels-1", changed); },
            DocumentErrorCode::invalid_entity, "unsupported connected link edit was accepted");
        require(document_snapshot_digest(source) == document_snapshot_digest(Document::fork(source).snapshot()),
            "rejected preview changed source");
    };
    reject_graph(graph.freeze("storey"));
    reject_graph(graph.disconnect("storey"));
    reject_graph(sketch::VerticalLevelGraph(graph.levels()));
    reject_graph(sketch::VerticalLevelGraph({{"ground", 0}, {"first", 3}, {"roof", 6}},
        {{"storey", "ground", "roof"}}));
    auto frozen_source = Document::create({stair, entity("levels-1", "vertical_levels",
        {{"model", nlohmann::json::parse(graph.freeze("storey").serialize())}})});
    require_error([&] { (void)sketch::prepare_vertical_level_edit(frozen_source.snapshot(), "levels-1", graph); },
        DocumentErrorCode::invalid_entity, "source frozen link was propagated");
    const auto source_digest = document_snapshot_digest(source);
    const auto live_digest = document_snapshot_digest(document.snapshot());
    for (const auto* field : {"form", "total_rise_m", "riser_count"}) {
        auto unsupported = stair;
        if (std::string_view(field) == "form") unsupported.properties[field] = "spiral_stair";
        else unsupported.properties.erase(field);
        const auto unsupported_source = [&] {
            if (std::string_view(field) == "form") {
                // Unknown forms remain opaque at admission, but cannot be propagated.
                return Document::create({unsupported, entity("levels-1", "vertical_levels",
                    {{"model", nlohmann::json::parse(graph.serialize())}})}).snapshot();
            }
            require_error([&] { (void)Document::create({unsupported, entity("levels-1", "vertical_levels",
                {{"model", nlohmann::json::parse(graph.serialize())}})}); },
                DocumentErrorCode::invalid_entity, "canonical stair with a missing field was admitted");
            // Exercise malformed retained-source refusal without bypassing live admission.
            return sketch::test::DetachedDocumentSnapshotFixture::mutate(source, [&](auto& fixture) {
                fixture.entities().at(stair.id) = unsupported;
            });
        }();
        require_error([&] { (void)sketch::prepare_vertical_level_edit(unsupported_source,
            "levels-1", graph.with_elevation("first", 3.2)); }, DocumentErrorCode::invalid_entity,
            "noncanonical connected stair was propagated");
        require(document_snapshot_digest(source) == source_digest &&
                document_snapshot_digest(document.snapshot()) == live_digest,
            "rejected malformed stair preview changed its source or live document");
    }
    auto malformed = nlohmann::json::parse(graph.serialize());
    malformed["levels"][1]["elevation_m"] = -1.0;
    try {
        (void)sketch::prepare_vertical_level_edit(source, "levels-1", sketch::VerticalLevelGraph::from_json(malformed));
        fail("malformed replacement graph was accepted");
    } catch (const sketch::VerticalLevelError&) {}
}

void test_room_volume_validation_is_atomic() {
    const auto rectangle = [](double x, double y, double w, double h) {
        auto result = nlohmann::json::array();
        for (const auto& edge : sketch::Boundary{{{x,y},{x+w,y},0}, {{x+w,y},{x+w,y+h},0},
                 {{x+w,y+h},{x,y+h},0}, {{x,y+h},{x,y},0}})
            result.push_back({{"start", {edge.start.x, edge.start.y}},
                {"end", {edge.end.x, edge.end.y}}, {"sweep_radians", 0.0}});
        return result;
    };
    auto room = entity("room-volume", "room", {{"boundary", rectangle(0,0,10,10)},
        {"holes", nlohmann::json::array({rectangle(1,1,2,2)})}, {"height_m", 3}, {"elevation_m", 0}});
    auto document = Document::create({room});
    const auto before = sketch::document_snapshot_digest(document.snapshot());
    for (const auto& holes : {nlohmann::json::array({rectangle(11,1,2,2)}),
             nlohmann::json::array({rectangle(0,1,2,2)}),
             nlohmann::json::array({rectangle(1,1,3,3), rectangle(2,2,3,3)}),
             nlohmann::json::array({rectangle(1,1,3,3), rectangle(2,2,1,1)})}) {
        auto invalid = room;
        invalid.properties["holes"] = holes;
        require_error([&] { document.apply(ApplyEntityChanges{0, {EntityChange::upsert(invalid)}, {}, "invalid room"}); },
            DocumentErrorCode::invalid_entity, "invalid complete room topology should be rejected");
        require(sketch::document_snapshot_digest(document.snapshot()) == before,
            "invalid room command must preserve the complete document");
    }
    for (const auto& replacement : std::vector<std::pair<std::string, nlohmann::json>>{
             {"height_m", 0}, {"height_m", "3"}, {"elevation_m", "0"},
             {"boundary", nlohmann::json::array()}, {"holes", nlohmann::json::object()},
             {"holes", nlohmann::json::array({nlohmann::json::array()})}}) {
        auto invalid = room;
        invalid.properties[replacement.first] = replacement.second;
        require_error([&] { (void)Document::create({invalid}); }, DocumentErrorCode::invalid_entity,
            "malformed complete room geometry or dimensions should be rejected");
    }
    auto legacy = room;
    legacy.properties.erase("height_m");
    require(Document::create({legacy}).snapshot().entities().at(legacy.id) == legacy,
        "legacy plan-only room must remain unchanged");
    auto aliases = room;
    aliases.properties["segments"] = aliases.properties.at("boundary");
    aliases.properties.erase("boundary");
    aliases.properties["height"] = 3;
    aliases.properties["elevation"] = 0;
    aliases.properties.erase("height_m");
    aliases.properties.erase("elevation_m");
    require(Document::create({aliases}).snapshot().entities().at(aliases.id) == aliases,
        "legacy volume aliases must remain supported");
    aliases.properties["height_m"] = 0;
    require_error([&] { (void)Document::create({aliases}); }, DocumentErrorCode::invalid_entity,
        "invalid canonical height must not fall back to a legacy alias");
}

void test_typed_command_codec_round_trips_and_rejects_tampering() {
    const auto asset = Asset::create("asset-1", "image/png",
        {std::byte{0x00}, std::byte{0x7f}, std::byte{static_cast<unsigned char>(0xff)}},
        {{"source", "fixture"}, {"scale", 1.25}});
    const ApplyEntityChanges apply{
        .expected_revision = 7,
        .entity_changes = {
            EntityChange::upsert(entity("label-1", "label", {{"text", "A#1"}, {"count", 3}},
                false, {{"vendor", "opaque"}})),
            EntityChange::erase("old-label"),
        },
        .asset_changes = {AssetChange::upsert(asset), AssetChange::erase("old-asset")},
        .message = "compound command",
    };
    const std::vector<sketch::Command> commands{
        sketch::Command{apply},
        sketch::Command{NameRevision{.expected_revision = 8, .name = "checkpoint"}},
        sketch::Command{sketch::TranslateBoundary{.expected_revision = 9,
            .translation = {"boundary-1", {1.25, -2.5}}}},
        sketch::Command{sketch::TranslateBoundaries{9,
            {{"boundary-1", {1.25, -2.5}}, {"boundary-2", {1.25, -2.5}}},
            {EntityChange::upsert(entity("label-2", "label", {{"text", "moved"}}))}, "Move group"}},
        sketch::Command{sketch::TransformBoundary{.expected_revision = 10,
            .transformation = {"boundary-1", {{2.0, 3.0}, 0.75, true, false, {-1.0, 4.0}}}}},
        sketch::Command{sketch::EditBoundaryGeometry{.expected_revision = 11,
            .edit = {"boundary-1", sketch::BoundaryGeometryEditKind::resize_segment,
                     "segment-1", {}, 4.25, sketch::BoundaryFixedEndpoint::end, true}}},
    };
    for (const auto& command : commands) {
        const auto encoded = sketch::command_to_json(command);
        const auto decoded = sketch::command_from_json(encoded);
        require(sketch::command_to_json(decoded) == encoded,
            "typed command JSON must round-trip canonically");
    }

    const auto source = Document::create({entity("property-1", "property")});
    const auto source_digest = sketch::document_snapshot_digest(source.snapshot());
    auto tampered = sketch::command_to_json(sketch::Command{apply});
    tampered["unexpected"] = true;
    require_error([&] { (void)sketch::command_from_json(tampered); },
        DocumentErrorCode::invalid_entity, "unknown command fields must be rejected");
    tampered = sketch::command_to_json(sketch::Command{apply});
    tampered["version"] = 2;
    require_error([&] { (void)sketch::command_from_json(tampered); },
        DocumentErrorCode::invalid_entity, "unsupported command versions must be rejected");
    tampered = sketch::command_to_json(sketch::Command{apply});
    tampered["asset_changes"][0]["asset"]["bytes_hex"] = "0g";
    require_error([&] { (void)sketch::command_from_json(tampered); },
        DocumentErrorCode::invalid_asset, "invalid serialized asset bytes must be rejected");
    require(sketch::document_snapshot_digest(source.snapshot()) == source_digest,
        "command decode rejection must not mutate a source snapshot");
}

void test_measured_translation_group_is_atomic_and_replayable() {
    using namespace sketch;
    const auto rectangle = [](const std::string& id, double x) {
        BoundaryConstructionRecord receipt;
        receipt.boundary_id = id;
        receipt.anchor = {x, 0};
        IdentifiedBoundary boundary{id, "measurement_boundary", {}};
        const Vec2 points[]{{x, 0}, {x + 2, 0}, {x + 2, 1}, {x, 1}};
        const char* rises[]{"0 m", "1 m", "0 m", "-1 m"};
        const char* runs[]{"2 m", "0 m", "-2 m", "0 m"};
        for (std::size_t i = 0; i < 4; ++i) {
            const auto edge = id + "-edge-" + std::to_string(i);
            const auto start = id + "-vertex-" + std::to_string(i);
            const auto end = id + "-vertex-" + std::to_string((i + 1) % 4);
            ConstructionReceipt step;
            step.segment_id = edge; step.kind = BoundaryConstructionKind::line_rise_run;
            step.start = points[i]; step.rise = parse_quantity(rises[i]); step.run = parse_quantity(runs[i]);
            receipt.edges.push_back({edge, start, end, step});
            boundary.segments.push_back({edge, start, end, {points[i], points[(i + 1) % 4], 0}});
        }
        auto result = encode_identified_boundary_entity(boundary);
        result.properties["boundary_authoring"] = encode_boundary_receipt_envelope(receipt);
        result.extensions["vendor"] = {{"opaque", id}};
        return result;
    };
    auto first = rectangle("first", 0);
    auto second = rectangle("second", 2);
    const auto dimension = encode_boundary_dimension_entity(
        BoundaryDimension{"dimension", "first", "first-edge-0", {1, -0.5}});
    auto label = entity("label", "label", {{"text", "before"}}, true, {{"vendor", "retain"}});
    PersistentConstraint relation;
    relation.id = "join"; relation.relation = ConstraintRelationKind::coincident;
    relation.bindings = {{"first", WallEndpointRole::end, "first-edge-0", "first-vertex-1"},
                         {"second", WallEndpointRole::start, "second-edge-0", "second-vertex-0"}};
    auto document = Document::create({first, second, dimension, label, encode_constraint_entity(relation)});
    const auto before = document.snapshot();
    label.properties["text"] = "after";
    TranslateBoundaries command{0, {{"first", {5, -3}}, {"second", {5, -3}}},
                               {EntityChange::upsert(label)}, "Move measured group"};
    const auto unchanged = [&] {
        require(document_snapshot_digest(document.snapshot()) == document_snapshot_digest(before),
                "rejected measured translation group must leave state and history unchanged");
    };
    auto invalid = command;
    invalid.expected_revision = 1;
    require_error([&] { document.apply(invalid); }, DocumentErrorCode::stale_revision, "stale group must reject"); unchanged();
    invalid = command; invalid.translations.clear();
    require_error([&] { document.apply(invalid); }, DocumentErrorCode::invalid_entity, "empty group must reject"); unchanged();
    invalid = command; invalid.translations.push_back(invalid.translations.front());
    require_error([&] { document.apply(invalid); }, DocumentErrorCode::duplicate_change, "duplicate owners must reject"); unchanged();
    invalid = command; invalid.translations.back().boundary_id = "missing";
    require_error([&] { document.apply(invalid); }, DocumentErrorCode::invalid_entity, "bad second owner must roll back first"); unchanged();
    invalid = command; invalid.translations.back().offset.x = std::numeric_limits<double>::infinity();
    require_error([&] { document.apply(invalid); }, DocumentErrorCode::invalid_entity, "nonfinite group must reject"); unchanged();
    invalid = command; invalid.translations.pop_back();
    require_error([&] { document.apply(invalid); }, DocumentErrorCode::constraint_violation, "partial connected move must reject atomically"); unchanged();
    invalid = command; invalid.entity_changes.push_back(EntityChange::upsert(first));
    require_error([&] { document.apply(invalid); }, DocumentErrorCode::duplicate_change, "owner overlap must reject"); unchanged();
    invalid = command; invalid.translations.front().offset = {};
    invalid.entity_changes.push_back(EntityChange::erase("dimension"));
    require_error([&] { document.apply(invalid); }, DocumentErrorCode::duplicate_change, "zero-offset owner still reserves dependent dimension"); unchanged();
    invalid = command; invalid.entity_changes.push_back(invalid.entity_changes.front());
    require_error([&] { document.apply(invalid); }, DocumentErrorCode::duplicate_change, "duplicate supplement must reject"); unchanged();
    auto wire = command_to_json(command);
    require(command_to_json(command_from_json(wire)) == wire, "group codec must retain exact proof");
    auto bad_wire = wire; bad_wire["translations"][1]["extra"] = true;
    require_error([&] { (void)command_from_json(bad_wire); }, DocumentErrorCode::invalid_entity, "unknown translation fields must reject");
    const auto preview = Document::preview_command(before, command);
    require(document.apply(command) == 1, "group must create exactly one command revision");
    const auto after = document.snapshot();
    require(after.entities() == preview.entities() && command_to_json(*after.history().back().boundary_translations) == wire,
            "group preview, state and retained proof must agree");
    for (const auto* id : {"first", "second"}) {
        const auto original = decode_boundary_receipt_envelope(before.entities().at(id).properties.at("boundary_authoring"));
        const auto moved = decode_boundary_receipt_envelope(after.entities().at(id).properties.at("boundary_authoring"));
        require(original.record->edges[0].receipt.run->original_expression == moved.record->edges[0].receipt.run->original_expression &&
                original.record->edges[1].receipt.rise->original_expression == moved.record->edges[1].receipt.rise->original_expression &&
                after.entities().at(id).extensions == before.entities().at(id).extensions,
                "group translation must preserve exact entries and opaque metadata");
    }
    const auto moved_dimension = decode_boundary_dimension_entity(after.entities().at("dimension"));
    require(moved_dimension.dimension->text_position.x == 6 && moved_dimension.dimension->text_position.y == -3.5 &&
            moved_dimension.dimension->segment_id == "first-edge-0" && after.entities().at("label") == label,
            "dependent dimensions and ordinary supplements must move once");
    for (int mutation = 0; mutation < 4; ++mutation) {
        sketch::test::DetachedDocumentSnapshotFixture forged(after);
        auto& record = forged.history().back();
        if (mutation == 0) record.boundary_translations.reset();
        if (mutation == 1) record.boundary_translations->translations.back().offset.x += 1;
        if (mutation == 2) record.boundary_translations->expected_revision = 1;
        if (mutation == 3) record.boundary_translations->entity_changes.clear();
        require_error([&] { (void)Document::fork(forged); },
                      mutation == 0 ? DocumentErrorCode::invalid_entity : DocumentErrorCode::invalid_history,
                      "missing or forged group proof must reject restore");
    }
    auto restored = Document::fork(after);
    restored.undo(restored.revision()); require(restored.snapshot().entities() == before.entities(), "group undo must be exact");
    restored.redo(restored.revision()); require(restored.snapshot().entities() == after.entities(), "group redo must be exact");
    restored.undo(restored.revision());
    command.expected_revision = restored.revision();
    const auto expected_branch_revision = restored.revision() + 1;
    require(restored.apply(command) == expected_branch_revision &&
            restored.snapshot().entities() == after.entities() &&
            Document::fork(restored.snapshot()).snapshot().entities() == after.entities(),
            "new batch after undo must replay from current state rather than abandoned branch");
    require(Document::fork_at_revision(restored.snapshot(), 1).snapshot().entities() == after.entities(),
            "historical fork must replay retained batch proof");
    auto locked = Document::fork(before); locked.mark_read_only("test lock"); command.expected_revision = 0;
    require_error([&] { locked.apply(command); }, DocumentErrorCode::read_only, "read-only group must reject");
    auto derived_document = Document::create({first, second});
    derived_document.apply(EditBoundaryGeometry{0,
        {"first", BoundaryGeometryEditKind::move_vertex, "first-vertex-3", {-0.25, 1}}});
    const auto derived_before = derived_document.snapshot();
    const auto evidence = derived_before.entities().at("first").extensions.at("boundary_geometry_derivation");
    TranslateBoundaries derived_command{derived_document.revision(), {{"first", {1, 2}}, {"second", {1, 2}}}, {}, "Move derived group"};
    derived_document.apply(derived_command);
    const auto derived_after = derived_document.snapshot();
    const auto& moved_evidence = derived_after.entities().at("first").extensions.at("boundary_geometry_derivation");
    require(moved_evidence.at("source_boundary_authoring") == evidence.at("source_boundary_authoring") &&
            moved_evidence.at("operations").size() == evidence.at("operations").size() + 1 &&
            Document::fork(derived_document.snapshot()).snapshot().entities() == derived_document.snapshot().entities(),
            "derived batch must append transform evidence and remain exactly replayable");
    auto laundering = Document::create({first, second});
    TranslateBoundaries forged_supplement{0, {{"second", {1, 2}}},
        {EntityChange::upsert(derived_before.entities().at("first"))}, "Propagate room relationships"};
    require_error([&] { laundering.apply(forged_supplement); }, DocumentErrorCode::invalid_entity,
                  "batch message must not authorize unrelated receipt or derivation mutation");
    require(laundering.revision() == 0, "invalid supplemental derivation must leave no partial move");
}

void test_boundary_constraint_transaction_preserves_proof_and_is_atomic() {
    using namespace sketch;
    BoundaryConstructionRecord receipt;
    receipt.boundary_id = "boundary";
    receipt.anchor = {0, 0};
    const Vec2 points[]{{0, 0}, {2, 0}, {2, 1}, {0, 1}};
    const char* rises[]{"0 m", "1 m", "0 m", "-1 m"};
    const char* runs[]{"2 m", "0 m", "-2 m", "0 m"};
    IdentifiedBoundary boundary{"boundary", "measurement_boundary", {}};
    for (std::size_t i = 0; i < 4; ++i) {
        const auto edge = "edge-" + std::to_string(i);
        const auto start = "vertex-" + std::to_string(i);
        const auto end = "vertex-" + std::to_string((i + 1) % 4);
        ConstructionReceipt step;
        step.segment_id = edge;
        step.kind = BoundaryConstructionKind::line_rise_run;
        step.start = points[i];
        step.rise = parse_quantity(rises[i]);
        step.run = parse_quantity(runs[i]);
        receipt.edges.push_back({edge, start, end, step});
        boundary.segments.push_back({edge, start, end, {points[i], points[(i + 1) % 4], 0}});
    }
    auto original = encode_identified_boundary_entity(boundary);
    const auto original_receipt = encode_boundary_receipt_envelope(receipt);
    original.properties["boundary_authoring"] = original_receipt;
    const auto dimension = encode_boundary_dimension_entity(
        BoundaryDimension{"dimension", "boundary", "edge-0", {1, -0.5}});
    PersistentConstraint relation;
    relation.id = "length";
    relation.relation = ConstraintRelationKind::fixed_length;
    relation.bindings = {{"boundary", WallEndpointRole::start, "edge-0", "vertex-0"},
                         {"boundary", WallEndpointRole::end, "edge-0", "vertex-1"}};
    relation.length = parse_quantity("2 m");
    auto document = Document::create({original, dimension, encode_constraint_entity(relation)});
    const auto before = document.snapshot();
    relation.length = parse_quantity("3 m");
    {
        auto translated = Document::fork(before);
        ApplyBoundaryConstraintChanges translation{0, {}, {}, "Translate constrained rectangle"};
        for (std::size_t i = 0; i < 4; ++i)
            translation.boundary_edits.push_back({"boundary", BoundaryGeometryEditKind::move_vertex,
                "vertex-" + std::to_string(i), {points[i].x + 5, points[i].y}});
        auto crossing = translation;
        std::swap(crossing.boundary_edits[1].target_position, crossing.boundary_edits[2].target_position);
        require_error([&] { translated.apply(crossing); }, DocumentErrorCode::invalid_entity,
                      "batch must reject a self-intersecting final polygon");
        auto reversed = translation;
        for (std::size_t i = 0; i < 4; ++i)
            reversed.boundary_edits[i].target_position.x = 5 - points[i].x;
        require_error([&] { translated.apply(reversed); }, DocumentErrorCode::invalid_entity,
                      "batch must reject reversed winding");
        auto duplicate = translation;
        duplicate.boundary_edits.push_back(duplicate.boundary_edits.front());
        require_error([&] { translated.apply(duplicate); }, DocumentErrorCode::invalid_entity,
                      "batch must reject duplicate vertex destinations");
        require(translated.revision() == 0 && translated.snapshot().entities() == before.entities(),
                "rejected batch changed the document");
        const auto preview = Document::preview_command(before, translation);
        require(translated.apply(command_from_json(command_to_json(translation))) == 1,
                "simultaneous translation must create one revision");
        const auto after_translation = translated.snapshot();
        require(preview.entities() == after_translation.entities(), "batch preview and apply differ");
        const auto moved = decode_identified_boundary_entity(after_translation.entities().at("boundary"));
        for (std::size_t i = 0; i < 4; ++i)
            require(moved.segments[i].segment.start.x == points[i].x + 5 &&
                    moved.segments[i].segment.start.y == points[i].y &&
                    moved.segments[i].segment_id == boundary.segments[i].segment_id,
                    "simultaneous translation lost final coordinates or identity");
        require(after_translation.entities().at("dimension") == dimension,
                "simultaneous translation changed dimension references");
        auto replayed = Document::fork(after_translation);
        replayed.undo(replayed.revision());
        require(replayed.snapshot().entities() == before.entities(), "batch undo is not exact");
        replayed.redo(replayed.revision());
        require(replayed.snapshot().entities() == after_translation.entities(), "batch redo is not exact");
    }
    ApplyBoundaryConstraintChanges command{
        0,
        {{"boundary", BoundaryGeometryEditKind::move_vertex, "vertex-1", {3, 0}},
         {"boundary", BoundaryGeometryEditKind::move_vertex, "vertex-2", {3, 1}}},
        {EntityChange::upsert(encode_constraint_entity(relation))},
        "Resize constrained boundary"};
    const auto unchanged = [&] {
        require(document.revision() == 0 && document.snapshot().entities() == before.entities(),
                "rejected boundary constraint transaction must be atomic");
    };
    auto invalid = command;
    invalid.expected_revision = 1;
    require_error([&] { document.apply(invalid); }, DocumentErrorCode::stale_revision,
                  "stale typed boundary constraint transaction must fail");
    unchanged();
    invalid = command;
    invalid.boundary_edits.back().target_id = "missing-vertex";
    require_error([&] { document.apply(invalid); }, DocumentErrorCode::invalid_entity,
                  "a malformed second edit must roll back the first");
    unchanged();
    invalid = command;
    invalid.entity_changes.clear();
    require_error([&] { document.apply(invalid); }, DocumentErrorCode::constraint_violation,
                  "partial geometry change must not violate retained relation");
    unchanged();
    invalid = command;
    invalid.entity_changes.push_back(invalid.entity_changes.front());
    require_error([&] { document.apply(invalid); }, DocumentErrorCode::duplicate_change,
                  "duplicate relation changes must fail");
    unchanged();
    invalid = command;
    invalid.entity_changes.push_back(EntityChange::upsert(original));
    require_error([&] { document.apply(invalid); }, DocumentErrorCode::invalid_entity,
                  "raw boundary payload must not enter typed transaction");
    unchanged();
    const auto encoded = command_to_json(command);
    require(command_to_json(command_from_json(encoded)) == encoded,
            "boundary constraint command must round-trip");
    auto malformed = encoded;
    malformed["boundary_edits"][1]["unexpected"] = true;
    require_error([&] { (void)command_from_json(malformed); }, DocumentErrorCode::invalid_entity,
                  "typed transaction codec must reject unknown fields");
    require(document.apply(command_from_json(encoded)) == 1,
            "typed boundary constraint transaction must create exactly one revision");
    const auto after = document.snapshot();
    const auto& edited = after.entities().at("boundary");
    const auto& proof = edited.extensions.at("boundary_geometry_derivation");
    require(proof.at("source_boundary_authoring") == original_receipt &&
                proof.at("operations").size() == 2,
            "typed transaction must retain original receipt and ordered edit evidence");
    const auto edited_boundary = decode_identified_boundary_entity(edited);
    for (std::size_t i = 0; i < boundary.segments.size(); ++i)
        require(edited_boundary.segments[i].segment_id == boundary.segments[i].segment_id &&
                    edited_boundary.segments[i].start_vertex_id == boundary.segments[i].start_vertex_id &&
                    edited_boundary.segments[i].end_vertex_id == boundary.segments[i].end_vertex_id,
                "boundary transaction must preserve every segment and vertex identity");
    require(after.entities().at("dimension") == dimension &&
                decode_boundary_dimension_entity(dimension).dimension->resolve(edited).segment_length() == 3,
            "dimension must keep its identity and resolve new constrained geometry");
    auto restored = Document::fork(after);
    sketch::test::DetachedDocumentSnapshotFixture tampered_history(after);
    auto& tampered_records = tampered_history.history();
    tampered_records.back().boundary_constraint_changes->boundary_edits.pop_back();
    require_error([&] { (void)Document::fork(tampered_history); }, DocumentErrorCode::invalid_history,
                  "history restore must reject an incomplete boundary transaction proof");
    tampered_history = after;
    auto& missing_records = tampered_history.history();
    missing_records.back().boundary_constraint_changes.reset();
    require_error([&] { (void)Document::fork(tampered_history); }, DocumentErrorCode::invalid_entity,
                  "history restore must reject stripped receipt mutation proof");
    restored.undo(restored.revision());
    require(restored.snapshot().entities() == before.entities(), "one undo must restore entire transaction");
    restored.redo(restored.revision());
    require(restored.snapshot().entities() == after.entities(), "one redo must restore entire transaction");
    auto raw = Document::fork(before);
    require_error([&] {
        raw.apply(ApplyEntityChanges{0, {EntityChange::upsert(edited),
            EntityChange::upsert(after.entities().at("length"))}, {}, command.message});
    }, DocumentErrorCode::invalid_entity, "raw edits must still reject receipt laundering");
}

}  // namespace

void test_direct_constraint_topology_admission() {
    using namespace sketch;
    const auto require_cycle_error=[](auto&& operation,std::string_view message) {
        try { operation(); }
        catch (const DocumentError& error) {
            require(error.code()==DocumentErrorCode::invalid_entity &&
                std::string_view(error.what()).find("wall-cycle")!=std::string_view::npos,
                "cycle refusal did not diagnose analytical winding/branch topology");
            return;
        }
        fail(message);
    };
    const auto wall_entity=[](std::string id,Segment baseline,double elevation=0.0) {
        return Entity{std::move(id),"wall",{{"baseline",{{"start",{baseline.start.x,baseline.start.y}},
            {"end",{baseline.end.x,baseline.end.y}},{"sweep_radians",baseline.sweep_radians}}},
            {"thickness_m",0.1},{"height_m",3},{"elevation_m",elevation}}};
    };
    const auto area=encode_identified_boundary_entity(IdentifiedBoundary{"area","measurement_boundary",{
        {"ab","a","b",{{100,100},{102,100},0}}, {"bc","b","c",{{102,100},{102,102},0}},
        {"cd","c","d",{{102,102},{100,102},0}}, {"da","d","a",{{100,102},{100,100},0}}}});
    for (const auto sweep : {0.0,0.6}) {
        for (int scenario=0;scenario<3;++scenario) {
            const Segment source{{0,0},{4,0},sweep};
            const Segment target{{0,0},{scenario==2 ? 5.0 : 6.0,0},sweep};
            const Segment obstacle=scenario==0 ? Segment{{5,-2},{5,2},0} : scenario==1 ?
                (sweep==0 ? Segment{{5,0},{7,0},0} : target) : Segment{{5,0},{7,2},0};
            auto document=Document::create({area,wall_entity("move",source),wall_entity("obstacle",obstacle)});
            document.mark_saved(document.revision());
            const auto before=document.snapshot();
            ApplyBoundaryConstraintChanges command{document.revision(),
                {{"area",BoundaryGeometryEditKind::move_vertex,"a",{100,100}}},{},"Forged topology"};
            command.wall_edits.push_back({"move",target,std::nullopt,sweep==0 ? 1ULL : 2ULL});
            require_error([&] { (void)Document::preview_command(before,command); },DocumentErrorCode::invalid_entity,
                "direct typed preview accepted a new crossing, overlap or implicit contact");
            require_error([&] { (void)document.apply(command); },DocumentErrorCode::invalid_entity,
                "direct typed apply accepted a new crossing, overlap or implicit contact");
            require(document.snapshot().entities()==before.entities() && document.revision()==before.revision() &&
                document.snapshot().history().size()==before.history().size() &&
                document.snapshot().saved_revision_optional()==before.saved_revision_optional(),
                "topology rejection changed document state or history");
        }
        // XY crossings in disjoint vertical extents remain valid.
        auto separated=Document::create({area,wall_entity("move",{{0,0},{4,0},sweep}),
            wall_entity("upper",{{5,-2},{5,2},0},5)});
        ApplyBoundaryConstraintChanges valid{separated.revision(),
            {{"area",BoundaryGeometryEditKind::move_vertex,"a",{100,100}}},{},"Separate elevations"};
        valid.wall_edits.push_back({"move",{{0,0},{6,0},sweep},std::nullopt,sweep==0 ? 1ULL : 2ULL});
        const auto preview=Document::preview_command(separated.snapshot(),valid);
        separated.apply(valid);
        require(separated.snapshot().entities()==preview.entities(),"valid separated-plane preview/apply differ");
        require(Document::fork(separated.snapshot()).snapshot().entities()==preview.entities(),"valid topology history replay differs");
        // Preserve existing draft intersections and endpoint contacts without
        // inventing a connection from coordinate equality.
        for (const bool contact : {false,true}) {
            auto existing=Document::create({area,wall_entity("move",{{0,0},{4,0},sweep}),
                wall_entity("other",contact ? Segment{{4,0},{4,2},0} : Segment{{2,-5},{2,5},0}),
                Entity{"legacy-marker","wall",{{"name","Opaque marker"}}}});
            ApplyBoundaryConstraintChanges keep{existing.revision(),
                {{"area",BoundaryGeometryEditKind::move_vertex,"a",{100,100}}},{},"Keep existing draft topology"};
            keep.wall_edits.push_back({"move",contact ? Segment{{-1,0},{4,0},sweep} : Segment{{0,0},{6,0},sweep},
                std::nullopt,sweep==0 ? 1ULL : 2ULL});
            existing.apply(keep);
            require(existing.snapshot().entities().at("legacy-marker").properties.at("name")=="Opaque marker",
                "unrelated nonphysical wall marker was interpreted or changed");
            require(Document::fork(existing.snapshot()).snapshot().entities()==existing.snapshot().entities(),
                "existing draft intersection cannot replay");
            if (contact) {
                auto source=Document::create({area,wall_entity("move",{{0,0},{4,0},sweep}),wall_entity("other",{{4,0},{4,2},0})});
                keep.expected_revision=source.revision(); keep.wall_edits[0].baseline={{4,0},{8,0},sweep};
                require_error([&] { (void)source.apply(keep); },DocumentErrorCode::invalid_entity,
                    "retained endpoint contact silently switched stable endpoint role");
            }
        }
        auto reverse=Document::create({area,wall_entity("move",{{0,0},{4,0},sweep})});
        valid.expected_revision=reverse.revision(); valid.wall_edits[0].baseline={{4,0},{0,0},sweep};
        require_error([&] { (void)reverse.apply(valid); },DocumentErrorCode::invalid_entity,
            "unconstrained typed proof reversed endpoint identity");
        // The same coordinate reversal remains an intentional ordinary object
        // transform, outside endpoint-authoring topology policy.
        auto transformed=reverse.snapshot().entities().at("move");
        transformed.properties["baseline"]["start"]={4,0}; transformed.properties["baseline"]["end"]={0,0};
        reverse.apply(ApplyEntityChanges{reverse.revision(),{EntityChange::upsert(transformed)}, {},"Explicit object transform"});
    }
    // A major analytical arc can have two proper intersections. Preserving
    // both is valid; silently turning one into an endpoint touch is refused.
    const double major=1.5*std::acos(-1.0);
    auto multiple=Document::create({area,wall_entity("move",{{0,0},{4,0},major}),wall_entity("other",{{-5,-2},{10,-2},0})});
    ApplyBoundaryConstraintChanges preserve{multiple.revision(),{{"area",BoundaryGeometryEditKind::move_vertex,"a",{100,100}}},{},"Two analytical crossings"};
    preserve.wall_edits.push_back({"move",{{0,0},{5,0},major},std::nullopt,2});
    multiple.apply(preserve);
    const auto valid_multiple=multiple.snapshot();
    require(Document::fork(valid_multiple).snapshot().entities()==valid_multiple.entities(),"two-crossing topology replay differs");
    auto contact_source=Document::create({area,wall_entity("move",{{0,0},{4,0},major}),wall_entity("other",{{-1,-2},{10,-2},0})});
    preserve.expected_revision=contact_source.revision();
    require_error([&] { (void)contact_source.apply(preserve); },DocumentErrorCode::invalid_entity,
        "aggregate proper kind hid loss of a proper crossing and new endpoint touch");
    const Vec2 endpoint{2+std::sqrt(8.0),-2};
    auto signatures=Document::create({area,wall_entity("move",{{0,0},{4,0},major}),
        wall_entity("other",{{-10,-2},endpoint,0})});
    preserve.expected_revision=signatures.revision(); preserve.wall_edits[0].baseline={{0,0},endpoint,major};
    require_error([&] { (void)signatures.apply(preserve); },DocumentErrorCode::invalid_entity,
        "same aggregate/count crossings hid a new unbound semantic endpoint contact");
    for (int scenario=0;scenario<8;++scenario) {
        const Vec2 corners[]{{0,0},{4,0},{4,3},{0,3}};
        std::vector<Entity> entities{area,
            {"property","property",{{"name","Property"}}},
            {"building","building",{{"name","Building"},{"property_id","property"}}},
            {"floor-a","floor",{{"name","A"},{"building_id","building"}}},
            {"floor-b","floor",{{"name","B"},{"building_id","building"}}},
            {"layer-a","layer",{{"floor_id","floor-a"}}},
            {"layer-b","layer",{{"floor_id","floor-b"}}}};
        const double sweep=scenario==7 ? 0.2 : 0.0;
        for (int i=0;i<4;++i) {
            auto owner=wall_entity("edge-"+std::to_string(i),{corners[i],corners[(i+1)%4],sweep},
                scenario==4 && i==3 ? 10.0 : 0.0);
            owner.properties["floor_id"]=scenario==3 && i==3 ? "floor-b" : "floor-a";
            owner.properties["layer_id"]=scenario==3 && i==3 ? "layer-b" : "layer-a";
            entities.push_back(std::move(owner));
        }
        const auto coincidence=[](std::string id,WallEndpointBinding first,WallEndpointBinding second) {
            PersistentConstraint relation;
            relation.id=std::move(id); relation.relation=ConstraintRelationKind::coincident;
            relation.bindings={std::move(first),std::move(second)};
            return encode_constraint_entity(relation);
        };
        for (int i=0;i<4;++i) {
            if (scenario==2 && i==3) continue;
            entities.push_back(coincidence("corner-"+std::to_string(i),
                {"edge-"+std::to_string(i),WallEndpointRole::end},
                {"edge-"+std::to_string((i+1)%4),WallEndpointRole::start}));
        }
        if (scenario==2) {
            entities.push_back(encode_identified_boundary_entity(IdentifiedBoundary{"bridge","measurement_boundary",{
                {"ab","a","b",{{0,0},{1,0},0}}, {"bc","b","c",{{1,0},{1,1},0}},
                {"cd","c","d",{{1,1},{0,1},0}}, {"da","d","a",{{0,1},{0,0},0}}}}));
            entities.push_back(coincidence("bridge-left",{"edge-3",WallEndpointRole::end},
                {"bridge",WallEndpointRole::start,"ab","a"}));
            entities.push_back(coincidence("bridge-right",{"bridge",WallEndpointRole::start,"ab","a"},
                {"edge-0",WallEndpointRole::start}));
        }
        const bool spur=scenario==1 || scenario==5 || scenario==6;
        if (spur) {
            auto owner=wall_entity("spur",{{0,0},{-2,-1},0},scenario==6 ? 10.0 : 0.0);
            owner.properties["floor_id"]=scenario==5 ? "floor-b" : "floor-a";
            owner.properties["layer_id"]=scenario==5 ? "layer-b" : "layer-a";
            entities.push_back(std::move(owner));
            entities.push_back(coincidence("spur-join",{"edge-0",WallEndpointRole::start},{"spur",WallEndpointRole::start}));
        }
        auto document=Document::create(entities);
        const auto before=document.snapshot();
        ApplyBoundaryConstraintChanges flip{document.revision(),{{"area",BoundaryGeometryEditKind::move_vertex,"a",{100,100}}},{},"Reflect endpoint cycle"};
        for (int i=0;i<4;++i) flip.wall_edits.push_back({"edge-"+std::to_string(i),
            {{10-corners[i].x,corners[i].y},{10-corners[(i+1)%4].x,corners[(i+1)%4].y},sweep},
            std::nullopt,sweep==0 ? 1ULL : 2ULL});
        if (spur) flip.wall_edits.push_back({"spur",{{10,0},{12,-1},0},std::nullopt});
        if (scenario==0) flip.entity_changes.push_back(EntityChange::erase("corner-0"));
        if (scenario==2) {
            const Vec2 points[]{{10,0},{11,0},{11,1},{10,1}};
            const char* ids[]{"a","b","c","d"};
            for (int i=0;i<4;++i) flip.boundary_edits.push_back({"bridge",BoundaryGeometryEditKind::move_vertex,ids[i],points[i]});
        }
        if (scenario==3 || scenario==4) {
            const auto preview=Document::preview_command(before,flip);
            document.apply(flip);
            require(document.snapshot().entities()==preview.entities(),"separate-plane component invented a fictitious winding cycle");
            require(Document::fork(document.snapshot()).snapshot().entities()==preview.entities(),"separate-plane cycle proof cannot replay");
        } else {
            require_cycle_error([&] { (void)Document::preview_command(before,flip); },
                "direct preview accepted winding reversal through removed join, branch or stable boundary bridge");
            require_cycle_error([&] { (void)document.apply(flip); },
                "direct apply accepted winding reversal through removed join, branch or stable boundary bridge");
            require(document.revision()==before.revision() && document.snapshot().entities()==before.entities(),
                "cycle winding refusal mutated source");
        }
    }
    // Swapping the two paths of a theta graph reverses its nonbasis loop,
    // although the two triangles in the deterministic cycle basis keep signs.
    // Arc sweeps remain exact and endpoint tangents, not chords, order branches.
    for (const auto sweep : {0.0,0.2}) {
        const Segment segments[]{ {{4,0},{0,0},0}, {{0,0},{2,1},sweep},
            {{2,1},{4,0},sweep}, {{0,0},{2,2},sweep}, {{2,2},{4,0},sweep} };
        const char* ids[]{"a-base","b-low","c-low","d-high","e-high"};
        std::vector<Entity> entities{area};
        for (int i=0;i<5;++i) entities.push_back(wall_entity(ids[i],segments[i]));
        const auto join=[&](std::string id,WallEndpointBinding first,WallEndpointBinding second) {
            PersistentConstraint relation;
            relation.id=std::move(id); relation.relation=ConstraintRelationKind::coincident;
            relation.bindings={std::move(first),std::move(second)};
            entities.push_back(encode_constraint_entity(relation));
        };
        join("A-base-low",{"a-base",WallEndpointRole::end},{"b-low",WallEndpointRole::start});
        join("A-low-high",{"b-low",WallEndpointRole::start},{"d-high",WallEndpointRole::start});
        join("B-base-low",{"a-base",WallEndpointRole::start},{"c-low",WallEndpointRole::end});
        join("B-low-high",{"c-low",WallEndpointRole::end},{"e-high",WallEndpointRole::end});
        join("L",{"b-low",WallEndpointRole::end},{"c-low",WallEndpointRole::start});
        join("H",{"d-high",WallEndpointRole::end},{"e-high",WallEndpointRole::start});
        auto document=Document::create(entities);
        const auto before=document.snapshot();
        ApplyBoundaryConstraintChanges swap{document.revision(),
            {{"area",BoundaryGeometryEditKind::move_vertex,"a",{100,100}}},{},"Swap theta paths"};
        const Segment targets[]{ {{0,0},{2,2},sweep}, {{2,2},{4,0},sweep},
            {{0,0},{2,1},sweep}, {{2,1},{4,0},sweep} };
        for (int i=1;i<5;++i) swap.wall_edits.push_back({ids[i],targets[i-1],std::nullopt,sweep==0 ? 1ULL : 2ULL});
        require_cycle_error([&] { (void)Document::preview_command(before,swap); },
            "theta preview accepted a nonbasis winding reversal");
        require_cycle_error([&] { (void)document.apply(swap); },
            "theta apply accepted a nonbasis winding reversal");
        require(document.revision()==before.revision() && document.snapshot().entities()==before.entities(),
            "theta refusal mutated source");
        ApplyBoundaryConstraintChanges rotate{document.revision(),swap.boundary_edits,{},"Rotate theta junction"};
        const auto quarter_turn=[](Vec2 value) { return Vec2{10-value.y,10+value.x}; };
        for (int i=0;i<5;++i) rotate.wall_edits.push_back({ids[i],
            {quarter_turn(segments[i].start),quarter_turn(segments[i].end),segments[i].sweep_radians},
            std::nullopt,segments[i].sweep_radians==0 ? 1ULL : 2ULL});
        const auto preview=Document::preview_command(before,rotate);
        document.apply(rotate);
        require(document.snapshot().entities()==preview.entities(),"valid analytical junction rotation differs from preview");
        require(Document::fork(document.snapshot()).snapshot().entities()==preview.entities(),
            "valid analytical junction rotation cannot replay");
    }
    for (const bool narrow : {false,true}) {
        const double low_sweep=narrow ? 0 : 2*std::atan(0.5), high_sweep=narrow ? 0 : 2*std::atan(0.75);
        const double extent=narrow ? 1e6 : 4, old_low=narrow ? 0.001 : 1, old_high=narrow ? 0.002 : 1.5;
        const double new_low=narrow ? old_high : 2, new_high=narrow ? old_low : 1.6;
        const Segment source[]{ {{extent,0},{0,0},0}, {{0,0},{extent/2,old_low},low_sweep},
            {{extent/2,old_low},{extent,0},low_sweep}, {{0,0},{extent/2,old_high},high_sweep},
            {{extent/2,old_high},{extent,0},high_sweep} };
        const Segment target[]{ source[0], {{0,0},{extent/2,new_low},low_sweep},
            {{extent/2,new_low},{extent,0},low_sweep}, {{0,0},{extent/2,new_high},high_sweep},
            {{extent/2,new_high},{extent,0},high_sweep} };
        const auto reverse=[](Segment segment) {
            std::swap(segment.start,segment.end); segment.sweep_radians=-segment.sweep_radians; return segment;
        };
        const auto loop=[&](const auto& segments,int kind) {
            return kind==0 ? Boundary{segments[0],segments[1],segments[2]} : kind==1 ?
                Boundary{segments[0],segments[3],segments[4]} :
                Boundary{segments[1],segments[2],reverse(segments[4]),reverse(segments[3])};
        };
        for (int i=0;i<3;++i) {
            const auto old_loop=loop(source,i), current_loop=loop(target,i);
            require(validate_boundary(old_loop,1e-6).empty() && validate_boundary(current_loop,1e-6).empty(),
                "tangential theta fixture does not have valid analytical source/result loops");
            require(std::abs(signed_area(old_loop))>1e-6 && std::abs(signed_area(current_loop))>1e-6 &&
                ((signed_area(old_loop)>0)==(signed_area(current_loop)>0))==(i<2),
                "tangential theta fixture must reverse only its nonbasis loop");
        }
        const auto signatures=[](const Segment& first,const Segment& second) {
            const auto hit=segment_intersection(first,second,1e-6);
            require(hit.kind!=SegmentIntersectionKind::indeterminate,"tangential theta intersection is indeterminate");
            const auto role=[](const Segment& segment,Vec2 point) {
                return std::hypot(segment.start.x-point.x,segment.start.y-point.y)<=1e-6 ? 0 :
                    std::hypot(segment.end.x-point.x,segment.end.y-point.y)<=1e-6 ? 1 : 2;
            };
            std::vector<std::pair<int,int>> contacts;
            for (const auto point : hit.points) contacts.emplace_back(role(first,point),role(second,point));
            std::sort(contacts.begin(),contacts.end());
            return std::make_pair(hit.kind,contacts);
        };
        for (int i=0;i<5;++i) for (int j=i+1;j<5;++j)
            require(signatures(source[i],source[j])==signatures(target[i],target[j]),
                "tangential theta fixture changes pair crossing/overlap/contact signatures");
        const char* ids[]{"a-base","b-low","c-low","d-high","e-high"};
        std::vector<Entity> entities{area};
        for (int i=0;i<5;++i) entities.push_back(wall_entity(ids[i],source[i]));
        const auto join=[&](std::string id,WallEndpointBinding first,WallEndpointBinding second) {
            PersistentConstraint relation;
            relation.id=std::move(id); relation.relation=ConstraintRelationKind::coincident;
            relation.bindings={std::move(first),std::move(second)};
            entities.push_back(encode_constraint_entity(relation));
        };
        join("A-base-low",{"a-base",WallEndpointRole::end},{"b-low",WallEndpointRole::start});
        join("A-low-high",{"b-low",WallEndpointRole::start},{"d-high",WallEndpointRole::start});
        join("B-base-low",{"a-base",WallEndpointRole::start},{"c-low",WallEndpointRole::end});
        join("B-low-high",{"c-low",WallEndpointRole::end},{"e-high",WallEndpointRole::end});
        join("L",{"b-low",WallEndpointRole::end},{"c-low",WallEndpointRole::start});
        join("H",{"d-high",WallEndpointRole::end},{"e-high",WallEndpointRole::start});
        auto document=Document::create(entities);
        const auto before=document.snapshot();
        ApplyBoundaryConstraintChanges swap{document.revision(),
            {{"area",BoundaryGeometryEditKind::move_vertex,"a",{100,100}}},{},
            narrow ? "Swap narrow straight theta paths" : "Swap tangential theta paths"};
        for (int i=1;i<5;++i) swap.wall_edits.push_back({ids[i],target[i],std::nullopt,narrow ? 1ULL : 2ULL});
        require_cycle_error([&] { (void)Document::preview_command(before,swap); },
            narrow ? "narrow straight theta preview accepted a nonbasis winding reversal" :
                "tangential theta preview accepted a nonbasis winding reversal");
        require_cycle_error([&] { (void)document.apply(swap); },
            narrow ? "narrow straight theta apply accepted a nonbasis winding reversal" :
                "tangential theta apply accepted a nonbasis winding reversal");
        require(document.revision()==before.revision() && document.snapshot().entities()==before.entities(),
            "tangential theta refusal mutated source");
        for (const auto angle : {std::acos(-1.0)/2,-1e-10}) {
            ApplyBoundaryConstraintChanges rotate{document.revision(),swap.boundary_edits,{},"Rotate tangential theta junction"};
            const PlanarTransform transform{{0,0},angle,false,false,{10,10}};
            for (int i=0;i<5;++i) rotate.wall_edits.push_back({ids[i],transform_segment(source[i],transform),
                std::nullopt,i==0 || narrow ? 1ULL : 2ULL});
            auto valid=Document::fork(before);
            const auto preview=Document::preview_command(before,rotate);
            valid.apply(rotate);
            require(valid.snapshot().entities()==preview.entities(),"tangential junction rotation differs from preview");
            require(Document::fork(valid.snapshot()).snapshot().entities()==preview.entities(),
                "tangential junction rotation cannot replay");
        }
    }
}

void test_curved_wall_proof_codec_and_replay() {
    using namespace sketch;
    Entity arc{"curve","wall",{{"baseline",{{"start",{0,0}},{"end",{4,0}},{"sweep_radians",0.6}}},
        {"thickness_m",0.1},{"height_m",3},{"elevation_m",0}}};
    auto document=Document::create({arc});
    ApplyBoundaryConstraintChanges command{document.revision(),{}, {},"Move curved endpoint"};
    command.wall_edits.push_back({arc.id,{{0,0},{5,0.2},0.6},std::nullopt,2});
    const auto wire=command_to_json(Command{command});
    require(wire.at("version")==3 && wire.at("wall_edits")[0].at("version")==2,
        "curved endpoint proof must carry explicit inner and outer versions");
    require(command_to_json(command_from_json(wire))==wire,"curved wall-only proof codec round trip differs");
    auto downgraded=wire; downgraded["version"]=2;
    require_error([&] { (void)command_from_json(downgraded); },DocumentErrorCode::invalid_entity,"curved outer downgrade accepted");
    downgraded=wire; downgraded["wall_edits"][0].erase("version");
    require_error([&] { (void)command_from_json(downgraded); },DocumentErrorCode::invalid_entity,"curved proof version stripping accepted");
    auto forged=command; forged.wall_edits[0].baseline.sweep_radians=0.7;
    require_error([&] { (void)document.apply(Command{forged}); },DocumentErrorCode::invalid_entity,"curved proof sweep forgery accepted");
    (void)document.apply(command_from_json(wire));
    const auto after=document.snapshot();
    require(Document::fork(after).snapshot().entities()==after.entities(),"curved wall-only history replay differs");
    sketch::test::DetachedDocumentSnapshotFixture stripped(after);
    auto& history=stripped.history();
    history.back().boundary_constraint_changes->wall_edits[0].version=1;
    require_error([&] { (void)Document::fork(stripped); },DocumentErrorCode::invalid_history,"downgraded history proof accepted");
    ConstraintWallGeometryEdit straight{"straight",{{0,0},{2,0},0},std::nullopt};
    require(!encode_constraint_wall_edit(straight).contains("version"),"legacy straight wall proof encoding changed");
    ApplyBoundaryConstraintChanges false_v3{0,{{"area",BoundaryGeometryEditKind::move_vertex,"a",{1,1}}}, {},"Legacy mixed"};
    false_v3.wall_edits.push_back(straight);
    auto legacy=command_to_json(Command{false_v3}); legacy["version"]=3;
    require_error([&] { (void)command_from_json(legacy); },DocumentErrorCode::invalid_entity,"v3 without curved proof accepted");
}

void test_physical_curve_input_proof_codec_and_restore() {
    using namespace sketch;
    const auto pi = std::acos(-1.0);
    const Entity arc{"physical-curve", "wall", {
        {"baseline", {{"start", {0,0}}, {"end", {8/pi,0}}, {"sweep_radians", pi}}},
        {"thickness_m", 0.14}, {"height_m", 3}, {"elevation_m", 0}}};
    auto document = Document::create({arc});
    ApplyBoundaryConstraintChanges command{0, {}, {}, "Resize physical curve"};
    command.wall_edits.push_back({arc.id, {{0,0},{12/pi,0},pi}, parse_quantity("6 m"), 3});
    const auto wire = command_to_json(Command{command});
    require(wire.at("version") == 5 && wire.at("wall_edits")[0].at("version") == 3,
        "physical curve input must have distinct inner and outer proof versions");
    require(command_to_json(command_from_json(wire)) == wire,
        "physical curve input proof must round-trip exactly");
    for (int version = 1; version <= 4; ++version) {
        auto old = wire; old["version"] = version;
        require_error([&] { (void)command_from_json(old); }, DocumentErrorCode::invalid_entity,
            "physical curve proof must not decode under an old command envelope");
    }
    auto missing = wire; missing["wall_edits"][0]["length_entry"] = nullptr;
    require_error([&] { (void)command_from_json(missing); }, DocumentErrorCode::invalid_entity,
        "physical curve proof must require its exact entry");
    auto false_v5 = wire; false_v5["wall_edits"][0]["version"] = 2;
    false_v5["wall_edits"][0]["length_entry"] = nullptr;
    require_error([&] { (void)command_from_json(false_v5); }, DocumentErrorCode::invalid_entity,
        "physical command envelope must contain an actual physical length proof");
    auto mixed = command;
    mixed.wall_edits.push_back({"second-curve", {{10,0},{15,0},0.6}, std::nullopt, 2});
    mixed.wall_edits.push_back({"straight", {{20,0},{25,0},0}, std::nullopt, 1});
    const auto mixed_wire = command_to_json(Command{mixed});
    require(mixed_wire.at("version") == 5 && command_to_json(command_from_json(mixed_wire)) == mixed_wire,
        "physical envelope must retain mixed physical, curved endpoint and straight proofs");
    const auto before = document.snapshot();
    const auto preview = Document::preview_command(before, command_from_json(wire));
    document.apply(command_from_json(wire));
    const auto after = document.snapshot();
    require(before.entities().at(arc.id) == arc && preview.entities() == after.entities(),
        "physical curve preview must be immutable and identical to commit");
    require(Document::fork(after).snapshot().entities() == after.entities(),
        "physical curve exact receipt must replay through a document fork");
    const auto& edited = after.entities().at(arc.id);
    const auto& receipt = edited.extensions.at("constraint_authoring").at("last_length_entry");
    require(receipt.at("version") == 2 && receipt.at("original_expression") == "6 m",
        "direct curve resize must retain a physical, exact-input receipt");
    require(Document::create({edited}).snapshot().entities().at(arc.id) == edited,
        "imported physical receipt without originating history must validate");
    auto forged = edited;
    forged.extensions["constraint_authoring"]["last_length_entry"]["baseline"]["end"][0] = 6;
    require_error([&] { (void)Document::create({forged}); }, DocumentErrorCode::invalid_entity,
        "restoration must reject a receipt baseline that differs from its wall");
    forged = edited;
    forged.properties["baseline"]["end"][0] = 6;
    forged.extensions["constraint_authoring"]["last_length_entry"]["baseline"]["end"][0] = 6;
    require_error([&] { (void)Document::create({forged}); }, DocumentErrorCode::invalid_entity,
        "matching wall and receipt baseline cannot substitute chord for physical length");
    auto future = edited;
    future.extensions["constraint_authoring"]["last_length_entry"]["version"] = 99;
    require(Document::create({future}).snapshot().entities().at(arc.id) == future,
        "future optional receipt metadata must remain preserved and opaque");
    document.undo(document.revision());
    require(document.snapshot().entities() == before.entities(), "physical curve undo differs");
    document.redo(document.revision());
    require(document.snapshot().entities() == after.entities(), "physical curve redo differs");
}

void test_envelope_v67_round_trips_through_command_codec() {
    using namespace sketch;
    const std::string digest(64, 'a');
    ApplyBoundaryConstraintChanges command;
    command.expected_revision = 3;
    command.message = "Duplicate component";
    command.qualified_embedded_assembly_copy_completion = true;
    command.qualified_embedded_assembly_copy_intent = nlohmann::json{
        {"version", 1},
        {"expected_revision", 3},
        {"source_snapshot_digest", digest},
        {"source_authoring_digest", digest},
        {"source_entities_digest", digest},
        {"source_saved_revision", nullptr},
        {"targets", nlohmann::json::array({nlohmann::json{
            {"catalog_id", "catalog-1"},
            {"instance_id", "inst-1"},
            {"copy_instance_id", "inst-2"},
            {"transform", nlohmann::json{
                {"pivot", nlohmann::json::array({0.0, 0.0, 0.0})},
                {"offset", nlohmann::json::array({1.0, 0.0, 0.0})},
                {"rotation_z_radians", 0.0},
                {"scale", 1.0},
                {"flip_horizontal", false},
                {"flip_vertical", false}
            }}
        }})},
        {"copied_dimension_ids", nlohmann::json::object()},
        {"message", "Duplicate component"}
    };
    const auto encoded = command_to_json(Command{command});
    require(encoded.at("version") == 67, "embedded assembly copy must serialize as envelope v67");
    const auto decoded = std::get<ApplyBoundaryConstraintChanges>(command_from_json(encoded));
    require(decoded.qualified_embedded_assembly_copy_completion &&
            decoded.expected_revision == 3 &&
            decoded.qualified_embedded_assembly_copy_intent == command.qualified_embedded_assembly_copy_intent,
            "envelope v67 must round-trip through command_from_json");
}

int main() {
    sketch::testing::noninteractive_errors();
    try {
        test_measured_translation_group_is_atomic_and_replayable();
        test_boundary_constraint_transaction_preserves_proof_and_is_atomic();
        test_room_volume_validation_is_atomic();
        test_connected_stair_level_edit();
        test_compound_change_is_atomic_and_references_are_checked();
        test_stale_revision_is_rejected();
        test_undo_redo_and_branch_history_are_preserved();
        test_snapshots_are_immutable_copies_and_saved_revision_can_lag_head();
        test_unknown_optional_data_is_preserved_and_unknown_required_is_read_only();
        test_duplicate_changes_fail_without_state_mutation();
        test_non_finite_json_number_rolls_back_compound_command();
        test_canonical_reference_fields_enforce_target_type();
        test_asset_id_is_not_misclassified_as_an_entity_reference();
        test_asset_references_are_structurally_validated_atomically();
        test_persisted_string_bounds_are_enforced_before_mutation();
        test_current_architecture_types_and_boundary_links_are_structurally_validated();
        test_composite_wall_layers_are_validated_at_document_boundary();
        test_embedded_architectural_models_are_validated_at_document_boundary();
        test_command_preview_replays_history_without_mutating_source();
        test_command_preview_rejects_invalid_stale_and_read_only_sources();
        test_validated_document_fork_preserves_authority_and_isolation();
        test_session_read_only_latch_survives_navigation_and_fork();
        test_typed_command_codec_round_trips_and_rejects_tampering();
        test_curved_wall_proof_codec_and_replay();
        test_physical_curve_input_proof_codec_and_restore();
        test_direct_constraint_topology_admission();
        test_envelope_v67_round_trips_through_command_codec();
    } catch (const std::exception& error) {
        std::cerr << "document_tests: unexpected exception: " << error.what() << '\n';
        return 1;
    } catch (...) {
        std::cerr << "document_tests: unexpected non-standard exception\n";
        return 1;
    }
    return 0;
}
