#pragma once

#include "sketch/annotation_catalog.hpp"
#include "sketch/document.hpp"

#include <QStringList>

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

class QWidget;

namespace sketch::desktop {

// Opens a single modal dialog to apply drawing-appearance updates atomically
// across heterogeneous multi-selections (areas, physical objects, labels).
// Unchecked properties leave existing per-item values and metadata untouched.
// Returns std::nullopt when cancelled or when no field was selected.
std::optional<ApplyEntityChanges> run_bulk_presentation_dialog(
    const DocumentSnapshot& source,
    const QStringList& selected_ids,
    const std::map<std::string, PresentationOverride, std::less<>>& object_defaults,
    const std::vector<SymbolDefinition>& symbol_catalog,
    const std::function<std::string(std::string_view)>& allocate_id,
    QWidget* parent);

} // namespace sketch::desktop
