#pragma once

#include "plan_canvas.hpp"

#include <set>
#include <string>
#include <vector>

namespace sketch::desktop {

// Separates exterior area outlines from edges shared by two adjacent closed
// areas. Shared edges move into hit_segments for picking and render once with
// a neutral thin separator stroke so exterior classification styles stay clean
// on screen and in PDF output. Areas with explicit appearance overrides remain
// unchanged.
void apply_exterior_area_outline_styling(
    std::vector<CanvasEntity>& entities,
    const std::set<std::string, std::less<>>& explicit_override_ids);

} // namespace sketch::desktop
