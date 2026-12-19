#pragma once

#include "sketch/building_entity.hpp"

#include <QDialog>
#include <QString>

#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace sketch::desktop {

// Dense, atomic authoring dialog for the bounded architectural object forms.
// The dialog owns no Document and only produces a candidate after submit has
// parsed, validated, and built the complete semantic entity.
class BuildingObjectDialog final : public QDialog {
public:
    explicit BuildingObjectDialog(std::optional<Entity> original = std::nullopt,
                                  bool metricUnits = false,
                                  QWidget* parent = nullptr);
    explicit BuildingObjectDialog(const DocumentSnapshot& source,
                                  std::optional<Entity> original = std::nullopt,
                                  bool metricUnits = false,
                                  QWidget* parent = nullptr);
    ~BuildingObjectDialog() override;

    BuildingObjectDialog(const BuildingObjectDialog&) = delete;
    BuildingObjectDialog& operator=(const BuildingObjectDialog&) = delete;

    // Empty until submit() succeeds.  A returned edit candidate is a merged
    // copy of the original entity, so opaque properties and extensions remain
    // available to the caller for an atomic Document command.
    [[nodiscard]] std::optional<Entity> candidate() const;
    // Supplemental host upgrades are returned only after successful submit.
    // coordinatedCandidates() orders those upgrades before the primary entity.
    [[nodiscard]] std::vector<Entity> relatedCandidates() const;
    [[nodiscard]] std::vector<Entity> coordinatedCandidates() const;

    // Uses the same widgets and parser as the dialog's Submit button.  On
    // success the dialog accepts itself; on failure it remains open and
    // exposes an inline error through lastError().
    [[nodiscard]] bool submit();

    [[nodiscard]] QString lastError() const;

private:
    class Impl;
    std::unique_ptr<Impl> m_impl;
};

// Direct read-only extraction of formatted placement fields for the properties
// inspector, avoiding dialog widget construction on selection refreshes.
[[nodiscard]] std::map<QString, QString> building_object_placement_display(
    const Entity& entity, bool metricUnits);

}  // namespace sketch::desktop
