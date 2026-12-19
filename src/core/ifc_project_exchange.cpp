#include "sketch/ifc_project_exchange.hpp"
#include "sketch/physical_wall_room.hpp"

#include "sketch/boundary_entity.hpp"
#include "sketch/constraint_phase_scope.hpp"
#include "sketch/wall_semantics.hpp"
#include "sketch/door_operation.hpp"
#include "sketch/opening_assembly.hpp"
#include "sketch/project_organization.hpp"
#include "sketch/project_import_worker.hpp"
#include "sketch/ifc_native_geometry.hpp"
#include "sketch/hosted_opening_geometry.hpp"
#include "sketch/stair_semantics.hpp"
#include "sketch/site_frame.hpp"
#include "sketch/assembly_document_adapter.hpp"
#include "sketch/terrain_surface.hpp"
#include "sketch/vertical_levels.hpp"
#include "sketch/roof_join_semantics.hpp"
#include "sketch/document_wall.hpp"
#include "sketch/corner_window.hpp"
#include "sketch/slab_plan_geometry.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace sketch {
namespace {

using Json = nlohmann::json;
constexpr double kTolerance = 1e-7;
constexpr std::string_view kPassageDescription =
    "Vertex framed passage (jambs and head; no leaf or glazing)";
constexpr std::string_view kPassageObjectType = "VertexFramedPassage";

[[noreturn]] void invalid() { throw std::invalid_argument("invalid_or_excessive_ifc"); }

void require(bool value) {
    if (!value) invalid();
}

constexpr std::size_t kMaximumMetadataDepth = 32;
constexpr std::size_t kMaximumRetainedMetadataCharge = 64 * 1024 * 1024;

std::size_t metadata_charge(const Json& metadata) {
    require(metadata.is_object());
    std::size_t charge = 0;
    const auto add_charge = [&](std::size_t bytes) {
        require(bytes <= kMaximumRetainedMetadataCharge - charge);
        charge += bytes;
    };
    const auto visit = [&](const auto& self, const Json& value, std::size_t depth) -> void {
        require(depth <= kMaximumMetadataDepth);
        add_charge(128);
        if (value.is_string()) add_charge(value.get_ref<const std::string&>().size());
        else if (value.is_object()) for (auto i = value.begin(); i != value.end(); ++i) {
            add_charge(i.key().size() + 128);
            self(self, i.value(), depth + 1);
        }
        else if (value.is_array()) for (const auto& member : value) self(self, member, depth + 1);
    };
    visit(visit, metadata, 0);
    return charge;
}

void validate_limits(const IfcExchangeLimits& limits) {
    const IfcExchangeLimits cap;
    require(limits.max_bytes > 0 && limits.max_bytes <= 256 * 1024 * 1024);
    require(limits.max_records > 0 && limits.max_records <= 500'000);
    require(limits.max_arguments > 0 && limits.max_arguments <= 4'000'000);
    require(limits.max_string_bytes > 0 && limits.max_string_bytes <= 65'536);
    require(limits.max_mesh_vertices > 0 && limits.max_mesh_vertices <= 1'000'000);
    require(limits.max_mesh_triangles > 0 && limits.max_mesh_triangles <= 2'000'000);
    (void)cap;
}

std::string_view trim(std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t' ||
                              value.front() == '\r' || value.front() == '\n'))
        value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' ||
                              value.back() == '\r' || value.back() == '\n'))
        value.remove_suffix(1);
    return value;
}

std::string upper(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (const auto character : value) {
        const auto c = static_cast<unsigned char>(character);
        result.push_back(static_cast<char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c));
    }
    return result;
}

template <typename Number>
Number number(std::string_view value) {
    value = trim(value);
    if (!value.empty() && value.front() == '+') value.remove_prefix(1);
    Number result{};
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
    require(!value.empty() && parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size());
    if constexpr (std::is_floating_point_v<Number>)
        require(std::isfinite(result) && std::abs(result) <= 1e12);
    return result;
}

bool is_allowed_codepoint(std::uint32_t cp) {
    if (cp == '\t' || cp == '\r' || cp == '\n') return true;
    if (cp >= 0x20u && cp <= 0x7Eu) return true;
    if (cp >= 0xA0u && cp <= 0x10FFFFu && !(cp >= 0xD800u && cp <= 0xDFFFu)) return true;
    return false;
}

std::uint32_t decode_utf8_at(std::string_view value, std::size_t& index) {
    const auto b0 = static_cast<unsigned char>(value[index]);
    if (b0 < 0x80u) {
        ++index;
        return b0;
    }
    if ((b0 & 0xE0u) == 0xC0u) {
        require(index + 1 < value.size());
        const auto b1 = static_cast<unsigned char>(value[index + 1]);
        require((b1 & 0xC0u) == 0x80u);
        const std::uint32_t cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
        require(cp >= 0x80u);
        index += 2;
        return cp;
    }
    if ((b0 & 0xF0u) == 0xE0u) {
        require(index + 2 < value.size());
        const auto b1 = static_cast<unsigned char>(value[index + 1]);
        const auto b2 = static_cast<unsigned char>(value[index + 2]);
        require((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u);
        const std::uint32_t cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
        require(cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu));
        index += 3;
        return cp;
    }
    if ((b0 & 0xF8u) == 0xF0u) {
        require(index + 3 < value.size());
        const auto b1 = static_cast<unsigned char>(value[index + 1]);
        const auto b2 = static_cast<unsigned char>(value[index + 2]);
        const auto b3 = static_cast<unsigned char>(value[index + 3]);
        require((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u);
        const std::uint32_t cp =
            ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) | ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
        require(cp >= 0x10000u && cp <= 0x10FFFFu);
        index += 4;
        return cp;
    }
    invalid();
}

void append_utf8(std::string& out, std::uint32_t cp) {
    require(is_allowed_codepoint(cp));
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

int step_hex_digit(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    return -1;
}

void append_hex_fixed(std::string& out, std::uint32_t value, int digits) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    for (int shift = (digits - 1) * 4; shift >= 0; shift -= 4) {
        out.push_back(kHex[(value >> shift) & 0xFu]);
    }
}

void printable(std::string_view value, const IfcExchangeLimits& limits) {
    require(value.size() <= limits.max_string_bytes);
    for (std::size_t index = 0; index < value.size();) {
        require(is_allowed_codepoint(decode_utf8_at(value, index)));
    }
}

std::vector<std::string> split_top_level(std::string_view value, std::size_t& argument_count,
                                         const IfcExchangeLimits& limits) {
    value = trim(value);
    if (value.empty()) return {};
    std::vector<std::string> result;
    std::size_t start = 0;
    int depth = 0;
    bool quoted = false;
    for (std::size_t index = 0; index < value.size(); ++index) {
        const auto c = value[index];
        if (c == '\'' ) {
            if (quoted && index + 1 < value.size() && value[index + 1] == '\'') {
                ++index;
            } else {
                quoted = !quoted;
            }
            continue;
        }
        if (quoted) continue;
        if (c == '(') { ++depth; require(depth <= 128); }
        else if (c == ')') {
            --depth;
            require(depth >= 0);
        } else if (c == ',' && depth == 0) {
            result.emplace_back(trim(value.substr(start, index - start)));
            start = index + 1;
        }
    }
    require(!quoted && depth == 0);
    result.emplace_back(trim(value.substr(start)));
    for (const auto& item : result) {
        require(!item.empty());
        if (++argument_count > limits.max_arguments) invalid();
        auto field_limits = limits;
        // Aggregate coordinate/index lists are bounded by file and mesh budgets;
        // max_string_bytes remains the limit for decoded STEP string values.
        if (item.front() == '(') field_limits.max_string_bytes = limits.max_bytes;
        printable(item, field_limits);
    }
    return result;
}

std::string_view inner_list(std::string_view value) {
    value = trim(value);
    require(value.size() >= 2 && value.front() == '(' && value.back() == ')');
    return value.substr(1, value.size() - 2);
}

std::optional<int> reference(std::string_view value) {
    value = trim(value);
    if (value.size() < 2 || value.front() != '#') return std::nullopt;
    const auto digits = value.substr(1);
    int id{};
    const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), id);
    if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size() || id <= 0)
        invalid();
    return id;
}

std::vector<int> references(std::string_view value) {
    std::vector<int> result;
    bool quoted = false;
    for (std::size_t index = 0; index < value.size();) {
        if (value[index] == '\'') {
            if (quoted && index + 1 < value.size() && value[index + 1] == '\'') index += 2;
            else { quoted = !quoted; ++index; }
            continue;
        }
        if (quoted) { ++index; continue; }
        if (value[index] != '#') { ++index; continue; }
        const auto begin = index++;
        while (index < value.size() && value[index] >= '0' && value[index] <= '9') ++index;
        const auto parsed = reference(value.substr(begin, index - begin));
        if (parsed) result.push_back(*parsed);
    }
    return result;
}

std::string decode_string(std::string_view value, const IfcExchangeLimits& limits) {
    value = trim(value);
    if (value == "$") return {};
    require(value.size() >= 2 && value.front() == '\'' && value.back() == '\'');
    const auto inner = value.substr(1, value.size() - 2);
    std::string result;
    result.reserve(inner.size());
    for (std::size_t index = 0; index < inner.size();) {
        if (inner[index] == '\'' && index + 1 < inner.size() && inner[index + 1] == '\'') {
            result.push_back('\'');
            index += 2;
            continue;
        }
        if (inner[index] == '\\') {
            if (index + 1 < inner.size() && inner[index + 1] == '\\') {
                result.push_back('\\');
                index += 2;
                continue;
            }
            if (index + 4 <= inner.size() && inner.substr(index, 4) == "\\X2\\") {
                const auto end = inner.find("\\X0\\", index + 4);
                if (end != std::string_view::npos && (end - (index + 4)) % 4 == 0 && end > index + 4) {
                    bool ok = true;
                    std::string decoded_run;
                    for (std::size_t pos = index + 4; pos < end; pos += 4) {
                        std::uint32_t cp = 0;
                        for (std::size_t k = 0; k < 4; ++k) {
                            const int d = step_hex_digit(inner[pos + k]);
                            if (d < 0) { ok = false; break; }
                            cp = (cp << 4) | static_cast<std::uint32_t>(d);
                        }
                        if (!ok || !is_allowed_codepoint(cp)) { ok = false; break; }
                        append_utf8(decoded_run, cp);
                    }
                    if (ok) {
                        result += decoded_run;
                        index = end + 4;
                        continue;
                    }
                }
            }
            if (index + 4 <= inner.size() && inner.substr(index, 4) == "\\X4\\") {
                const auto end = inner.find("\\X0\\", index + 4);
                if (end != std::string_view::npos && (end - (index + 4)) % 8 == 0 && end > index + 4) {
                    bool ok = true;
                    std::string decoded_run;
                    for (std::size_t pos = index + 4; pos < end; pos += 8) {
                        std::uint32_t cp = 0;
                        for (std::size_t k = 0; k < 8; ++k) {
                            const int d = step_hex_digit(inner[pos + k]);
                            if (d < 0) { ok = false; break; }
                            cp = (cp << 4) | static_cast<std::uint32_t>(d);
                        }
                        if (!ok || !is_allowed_codepoint(cp)) { ok = false; break; }
                        append_utf8(decoded_run, cp);
                    }
                    if (ok) {
                        result += decoded_run;
                        index = end + 4;
                        continue;
                    }
                }
            }
            if (index + 5 <= inner.size() && inner.substr(index, 3) == "\\X\\") {
                const int hi = step_hex_digit(inner[index + 3]);
                const int lo = step_hex_digit(inner[index + 4]);
                if (hi >= 0 && lo >= 0) {
                    const auto cp = static_cast<std::uint32_t>((hi << 4) | lo);
                    if (is_allowed_codepoint(cp)) {
                        append_utf8(result, cp);
                        index += 5;
                        continue;
                    }
                }
            }
            if (index + 4 <= inner.size() && inner.substr(index, 3) == "\\S\\") {
                const auto raw = static_cast<unsigned char>(inner[index + 3]);
                const auto cp = static_cast<std::uint32_t>(raw) + 0x80u;
                if (raw >= 0x20u && raw <= 0x7Eu && is_allowed_codepoint(cp)) {
                    append_utf8(result, cp);
                    index += 4;
                    continue;
                }
            }
            if (index + 4 <= inner.size() && inner[index + 1] == 'P' &&
                inner[index + 2] >= 'A' && inner[index + 2] <= 'I' && inner[index + 3] == '\\') {
                index += 4;
                continue;
            }
        }
        result.push_back(inner[index++]);
    }
    printable(result, limits);
    return result;
}

std::string step_string(std::string_view value, const IfcExchangeLimits& limits) {
    printable(value, limits);
    std::string result("'");
    result.reserve(value.size() + 2);
    for (std::size_t index = 0; index < value.size();) {
        const auto cp = decode_utf8_at(value, index);
        if (cp < 0x80u) {
            const char ch = static_cast<char>(cp);
            result.push_back(ch);
            if (ch == '\'' || ch == '\\') result.push_back(ch);
        } else if (cp <= 0xFFFFu) {
            result += "\\X2\\";
            append_hex_fixed(result, cp, 4);
            while (index < value.size()) {
                std::size_t peek = index;
                const auto next = decode_utf8_at(value, peek);
                if (next < 0x80u || next > 0xFFFFu) break;
                append_hex_fixed(result, next, 4);
                index = peek;
            }
            result += "\\X0\\";
        } else {
            result += "\\X4\\";
            append_hex_fixed(result, cp, 8);
            while (index < value.size()) {
                std::size_t peek = index;
                const auto next = decode_utf8_at(value, peek);
                if (next <= 0xFFFFu) break;
                append_hex_fixed(result, next, 8);
                index = peek;
            }
            result += "\\X0\\";
        }
    }
    result.push_back('\'');
    return result;
}

bool passage_product(std::string_view type, const std::vector<std::string>& fields,
                     const IfcExchangeLimits& limits) {
    return type == "IFCBUILDINGELEMENTPROXY" && fields.size() == 9 &&
        fields[7] == "$" && fields[8] == ".NOTDEFINED." &&
        decode_string(fields[3], limits) == kPassageDescription &&
        decode_string(fields[4], limits) == kPassageObjectType;
}

std::string real_text(double value) {
    require(std::isfinite(value) && std::abs(value) <= 1e12);
    char buffer[64]{};
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value,
                                      std::chars_format::general, 17);
    require(result.ec == std::errc{});
    std::string text(buffer, result.ptr);
    if (text == "-0" || text == "-0.0") text = "0";
    // STEP distinguishes INTEGER from REAL lexically, including defined length
    // measures. to_chars emits whole-valued doubles without a decimal point.
    if (text.find_first_of(".eE") == std::string::npos) text += '.';
    return text;
}

struct StepRecord {
    int id{};
    std::string type;
    std::string args;
};

struct ParsedStep {
    std::vector<StepRecord> records;
    std::map<int, std::size_t> by_id;
    std::size_t argument_count{};
    bool coordinate_operations{};
};

std::size_t statement_end(std::string_view text, std::size_t cursor, std::size_t end) {
    bool quoted = false;
    int depth = 0;
    for (std::size_t index = cursor; index < end; ++index) {
        const auto c = text[index];
        if (c == '\'') {
            if (quoted && index + 1 < end && text[index + 1] == '\'') ++index;
            else quoted = !quoted;
        } else if (!quoted) {
            if (c == '(') ++depth;
            else if (c == ')') { --depth; require(depth >= 0); }
            else if (c == ';' && depth == 0) return index;
        }
    }
    invalid();
}

StepRecord parse_record(std::string_view statement, const IfcExchangeLimits& limits) {
    statement = trim(statement);
    require(!statement.empty() && statement.front() == '#');
    const auto equal = statement.find('=');
    require(equal != std::string_view::npos);
    const auto id = number<int>(statement.substr(1, equal - 1));
    require(id > 0);
    const auto open = statement.find('(', equal + 1);
    require(open != std::string_view::npos);
    const auto close = statement.rfind(')');
    require(close != std::string_view::npos && close > open);
    require(trim(statement.substr(close + 1)).empty());
    const auto type_view = trim(statement.substr(equal + 1, open - equal - 1));
    require(!type_view.empty());
    printable(type_view, limits);
    return {id, upper(type_view), std::string(statement.substr(open + 1, close - open - 1))};
}

ParsedStep parse_step(std::string_view bytes, const IfcExchangeLimits& limits) {
    validate_limits(limits);
    require(bytes.size() <= limits.max_bytes && !bytes.empty());
    for (const auto c : bytes) {
        const auto value = static_cast<unsigned char>(c);
        require(value == '\t' || value == '\r' || value == '\n' || (value >= 32 && value <= 126));
    }
    const auto text = std::string(bytes);
    const auto normalized = upper(text);
    const auto iso = normalized.find("ISO-10303-21;");
    const auto header = normalized.find("HEADER;", iso == std::string::npos ? 0 : iso);
    const auto data = normalized.find("DATA;", header == std::string::npos ? 0 : header);
    const auto data_end = normalized.find("ENDSEC;", data == std::string::npos ? 0 : data + 5);
    const auto finish = normalized.find("END-ISO-10303-21;", data_end == std::string::npos ? 0 : data_end + 7);
    const auto header_end = normalized.find("ENDSEC;", header == std::string::npos ? 0 : header + 7);
    const auto schema = normalized.find("FILE_SCHEMA", header == std::string::npos ? 0 : header);
    const auto schema_end = schema == std::string::npos ? std::string::npos : normalized.find(';', schema);
    const auto schema_text = schema == std::string::npos || schema_end == std::string::npos
        ? std::string{} : normalized.substr(schema, schema_end - schema);
    require(iso == 0 && header != std::string::npos && data != std::string::npos &&
            data_end != std::string::npos && finish != std::string::npos &&
            header_end != std::string::npos && header_end < data && data < data_end &&
            schema != std::string::npos && schema < header_end && schema_end != std::string::npos &&
            (schema_text.find("IFC4") != std::string::npos ||
             schema_text.find("IFC2X3") != std::string::npos));
    const auto finish_end = finish + std::string_view("END-ISO-10303-21;").size();
    require(trim(normalized.substr(finish_end)).empty());

    ParsedStep result;
    std::size_t cursor = data + 5;
    while (cursor < data_end) {
        while (cursor < data_end && (text[cursor] == ' ' || text[cursor] == '\t' ||
                                     text[cursor] == '\r' || text[cursor] == '\n')) ++cursor;
        if (cursor >= data_end) break;
        const auto end = statement_end(text, cursor, data_end);
        auto record = parse_record(std::string_view(text).substr(cursor, end - cursor), limits);
        require(result.records.size() < limits.max_records);
        require(result.by_id.emplace(record.id, result.records.size()).second);
        result.records.push_back(std::move(record));
        const auto& added_type = result.records.back().type;
        result.coordinate_operations = result.coordinate_operations ||
            added_type == "IFCCOORDINATEOPERATION" || added_type == "IFCMAPCONVERSION" ||
            added_type == "IFCRIGIDOPERATION";
        cursor = end + 1;
    }
    require(cursor == data_end);
    for (const auto& record : result.records)
        (void)split_top_level(record.args, result.argument_count, limits);
    return result;
}

const StepRecord* find_record(const ParsedStep& parsed, int id) {
    const auto found = parsed.by_id.find(id);
    return found == parsed.by_id.end() ? nullptr : &parsed.records[found->second];
}

struct Point3 { double x{}, y{}, z{}; };

// Supported native mesh placement subset: a proper rigid frame with global Z
// up. Its derived Y is Z cross X, never a reflection or an independent scale.
struct RigidFrame {
    Point3 origin;
    Vec2 x{1.0, 0.0};
};

Point3 world_point(const RigidFrame& frame, Point3 local) {
    return {frame.origin.x + frame.x.x * local.x - frame.x.y * local.y,
            frame.origin.y + frame.x.y * local.x + frame.x.x * local.y,
            frame.origin.z + local.z};
}

bool bounded_point(Point3 point) {
    return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z) &&
        std::abs(point.x) <= 1e12 && std::abs(point.y) <= 1e12 && std::abs(point.z) <= 1e12;
}

bool same_frame(const RigidFrame& left, const RigidFrame& right) {
    return std::abs(left.origin.x-right.origin.x) <= kTolerance &&
        std::abs(left.origin.y-right.origin.y) <= kTolerance &&
        std::abs(left.origin.z-right.origin.z) <= kTolerance &&
        std::hypot(left.x.x-right.x.x, left.x.y-right.x.y) <= kTolerance;
}

Point3 point_record(const StepRecord& record, std::size_t& argument_count,
                    const IfcExchangeLimits& limits) {
    require(record.type == "IFCCARTESIANPOINT");
    const auto outer = split_top_level(record.args, argument_count, limits);
    require(outer.size() == 1);
    const auto coordinates = split_top_level(inner_list(outer.front()), argument_count, limits);
    require(coordinates.size() >= 2 && coordinates.size() <= 3);
    Point3 point{number<double>(coordinates[0]), number<double>(coordinates[1]),
                 coordinates.size() == 3 ? number<double>(coordinates[2]) : 0.0};
    require(std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z));
    return point;
}

std::vector<int> list_references(std::string_view value, std::size_t& argument_count,
                                 const IfcExchangeLimits& limits) {
    const auto fields = split_top_level(inner_list(value), argument_count, limits);
    std::vector<int> result;
    for (const auto& field : fields) {
        const auto id = reference(field);
        require(id.has_value());
        result.push_back(*id);
    }
    return result;
}

bool same_point(Vec2 left, Vec2 right) {
    return std::hypot(left.x - right.x, left.y - right.y) <= kTolerance;
}

Json boundary_json(const Boundary& boundary) {
    Json result = Json::array();
    for (const auto& segment : boundary) {
        result.push_back({{"start", {segment.start.x, segment.start.y}},
                          {"end", {segment.end.x, segment.end.y}},
                          {"sweep_radians", segment.sweep_radians}});
    }
    return result;
}

std::optional<Vec2> read_point(const Json& value) {
    if (!value.is_array() || value.size() != 2 || !value[0].is_number() || !value[1].is_number())
        return std::nullopt;
    const Vec2 point{value[0].get<double>(), value[1].get<double>()};
    return std::isfinite(point.x) && std::isfinite(point.y) ? std::optional<Vec2>(point) : std::nullopt;
}

std::optional<Segment> read_segment(const Json& value) {
    if (!value.is_object() || !value.contains("start") || !value.contains("end") ||
        !value.contains("sweep_radians")) return std::nullopt;
    const auto start = read_point(value.at("start"));
    const auto end = read_point(value.at("end"));
    if (!start || !end || !value.at("sweep_radians").is_number()) return std::nullopt;
    const auto sweep = value.at("sweep_radians").get<double>();
    return std::isfinite(sweep) ? std::optional<Segment>(Segment{*start, *end, sweep}) : std::nullopt;
}

std::optional<double> positive_property(const Json& metadata, const char* key) {
    const auto found = metadata.find(key);
    if (found == metadata.end() || !found->is_number()) return std::nullopt;
    const auto value = found->get<double>();
    if (!std::isfinite(value) || value <= kTolerance || value > 1e12) return std::nullopt;
    return value;
}

std::optional<Boundary> read_boundary(const Entity& entity) {
    try {
        if (can_recognize_boundary_entity_type(entity.type)) {
            const auto version = inspect_boundary_entity_version(entity);
            if (version.format == BoundaryEntityFormat::identified_v1)
                return boundary_geometry(decode_identified_boundary_entity(entity));
            if (version.format == BoundaryEntityFormat::unsupported_version)
                return std::nullopt;
        }
        const auto* value = entity.properties.is_object() && entity.properties.contains("boundary")
            ? &entity.properties.at("boundary") : nullptr;
        if (!value && entity.properties.is_object() && entity.properties.contains("segments"))
            value = &entity.properties.at("segments");
        if (!value || !value->is_array() || value->empty()) return std::nullopt;
        Boundary result;
        for (const auto& item : *value) {
            const auto segment = read_segment(item);
            if (!segment) return std::nullopt;
            result.push_back(*segment);
        }
        return result;
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<Segment> read_baseline(const Entity& entity) {
    if (!entity.properties.is_object() || !entity.properties.contains("baseline")) return std::nullopt;
    return read_segment(entity.properties.at("baseline"));
}

void add_diagnostic(std::vector<IfcProjectDiagnostic>& output, std::string id,
                    std::string kind, std::string code) {
    output.push_back({std::move(id), std::move(kind), std::move(code)});
}

class StepBuilder {
public:
    explicit StepBuilder(const IfcExchangeLimits& limits) : limits_(limits) {
        serialized_bytes_ = finish(false).size();
    }

    int add(std::string type, std::string args) {
        require(records_.size() < limits_.max_records);
        const auto bytes = 6 + std::to_string(next_id_).size() + type.size() + args.size();
        if (bounded_add_) require(serialized_bytes_ <= limits_.max_bytes && bytes <= limits_.max_bytes - serialized_bytes_);
        records_.push_back({next_id_++, std::move(type), std::move(args)});
        serialized_bytes_ += bytes;
        return records_.back().id;
    }

    struct Checkpoint { std::size_t records; int next_id; std::size_t bytes; bool bounded; };
    [[nodiscard]] Checkpoint checkpoint() const { return {records_.size(), next_id_, serialized_bytes_, bounded_add_}; }
    void rollback(Checkpoint point) { records_.resize(point.records); next_id_ = point.next_id; serialized_bytes_ = point.bytes; bounded_add_ = point.bounded; }
    void bounded_add(bool bounded) { bounded_add_ = bounded; }

    std::string finish(bool bounded = true) const {
        std::string result;
        result.reserve(records_.size() * 80 + 256);
        result += "ISO-10303-21;\nHEADER;\n";
        // A bounded IFC4 subset, not a claim of externally qualified MVD conformance.
        result += "FILE_DESCRIPTION(('Vertex IFC4 exchange subset'),'2;1');\n";
        result += "FILE_NAME('vertex-project.ifc','1970-01-01T00:00:00',('Vertex'),('Vertex'),'Vertex','Vertex','');\n";
        result += "FILE_SCHEMA(('IFC4'));\nENDSEC;\nDATA;\n";
        for (const auto& record : records_) {
            result += '#';
            result += std::to_string(record.id);
            result += '=';
            result += record.type;
            result += '(';
            result += record.args;
            result += ");\n";
        }
        result += "ENDSEC;\nEND-ISO-10303-21;\n";
        if (bounded) require(result.size() <= limits_.max_bytes);
        return result;
    }

private:
    const IfcExchangeLimits& limits_;
    int next_id_{1};
    std::size_t serialized_bytes_{};
    bool bounded_add_{};
    std::vector<StepRecord> records_;
};

std::string ref(int id) { return '#' + std::to_string(id); }

std::string guid_for(std::string_view source, std::size_t ordinal) {
    std::uint64_t hash = 1469598103934665603ULL ^ static_cast<std::uint64_t>(ordinal);
    for (const auto c : source) {
        hash ^= static_cast<unsigned char>(c);
        hash *= 1099511628211ULL;
    }
    static constexpr char alphabet[] =
        "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_$";
    std::string result(22, '0');
    for (auto& c : result) {
        c = alphabet[hash & 63U];
        hash = (hash >> 6U) ^ (hash * 0x9e3779b97f4a7c15ULL);
    }
    result.front() = alphabet[static_cast<unsigned char>(result.front()) & 3U];
    return result;
}

std::vector<Vec2> linear_points(const Boundary& boundary, bool& closed) {
    require(!boundary.empty());
    std::vector<Vec2> result;
    result.reserve(boundary.size() + 1);
    for (const auto& segment : boundary) {
        require(std::isfinite(segment.sweep_radians));
        if (std::abs(segment.sweep_radians) > kTolerance) return {};
        result.push_back(segment.start);
    }
    closed = same_point(boundary.back().end, boundary.front().start);
    if (!closed) result.push_back(boundary.back().end);
    else result.push_back(boundary.front().start);
    return result;
}

struct ExportContext {
    const IfcExchangeLimits& limits;
    StepBuilder builder;
    int owner_history{};
    int origin{};
    int z_direction{};
    int axis_placement{};
    int placement{};
    int representation_context{};
    int project{};
    int world_placement{};
    int storey{};
    int default_storey{};
    std::map<int, std::vector<int>> contained_products;
    std::map<std::string,int,std::less<>> spatial_ids;
    std::map<std::string,int,std::less<>> spatial_placements;
    std::map<std::string,int,std::less<>> material_ids;
    SitePresentationPlacement presentation;
    std::map<std::string,SitePresentationPlacement,std::less<>> site_placements;
    std::map<std::string,AssemblyExpansion,std::less<>> assembly_expansions;
    std::map<std::string,std::map<std::string,std::string,std::less<>>,std::less<>> assembly_material_names;
    std::map<std::string,std::vector<const Entity*>,std::less<>> hosted_openings;
    std::set<std::string,std::less<>> corner_hosts;
    bool corner_batch_attempted{};
    std::set<std::string,std::less<>> inactive_design_ids;
    const Entity* authored_entity{};
    std::size_t ordinal{};
    std::map<std::string, int, std::less<>> product_ids;
    std::vector<std::pair<std::string, std::string>> opening_host_links;
    std::vector<std::pair<std::string, std::string>> railing_host_links;
    std::set<std::string, std::less<>> fresh_stair_proofs;
    project_import_detail::GeometryBudget native_work;
    project_import_detail::GeometryBudget join_work{0, 0, "ifc_native_join_work_budget_exceeded"};
    std::size_t mesh_vertices{};
    std::size_t mesh_triangles{};
    std::size_t retained_metadata_charge{};

    explicit ExportContext(const IfcExchangeLimits& limits, bool authored_spatial) : limits(limits), builder(limits) {
        const auto person = builder.add("IFCPERSON", "$,$,'Vertex',$,$,$,$,$");
        const auto organization = builder.add("IFCORGANIZATION", "$,'Private',$,$,$");
        const auto person_org = builder.add("IFCPERSONANDORGANIZATION",
                                            ref(person) + "," + ref(organization) + ",$");
        const auto application = builder.add("IFCAPPLICATION",
                                             ref(organization) + ",'1.0','Vertex','VX'");
        owner_history = builder.add("IFCOWNERHISTORY", ref(person_org) + "," + ref(application) +
            ",$,.ADDED.,$,$,$,0");
        const auto unit = builder.add("IFCSIUNIT", "* ,.LENGTHUNIT.,$,.METRE.");
        const auto units = builder.add("IFCUNITASSIGNMENT", "(" + ref(unit) + ")");
        origin = builder.add("IFCCARTESIANPOINT", "(0.,0.,0.)");
        z_direction = builder.add("IFCDIRECTION", "(0.,0.,1.)");
        axis_placement = builder.add("IFCAXIS2PLACEMENT3D", ref(origin) + ",$,$");
        placement = builder.add("IFCLOCALPLACEMENT", "$," + ref(axis_placement));
        world_placement = placement;
        representation_context = builder.add("IFCGEOMETRICREPRESENTATIONCONTEXT",
            "$,'Model',3,0.0000001," + ref(axis_placement) + ",$");
        project = builder.add("IFCPROJECT", root("project", "Vertex project") +
            ",$,$,$,(" + ref(representation_context) + ")," + ref(units));
        if (!authored_spatial) default_hierarchy();
    }

    void default_hierarchy() {
        if (default_storey) { storey=default_storey; return; }
        const auto site = builder.add("IFCSITE", root("site", "Default site") +
            ",$," + ref(world_placement) + ",$,$,.ELEMENT.,$,$,$,$,$");
        const auto building = builder.add("IFCBUILDING", root("building", "Default building") +
            ",$," + ref(world_placement) + ",$,$,.ELEMENT.,$,$,$");
        storey = builder.add("IFCBUILDINGSTOREY", root("storey", "Default storey") +
            ",$," + ref(world_placement) + ",$,$,.ELEMENT.,0.");
        default_storey=storey;
        aggregate(project, site, "project-site");
        aggregate(site, building, "site-building");
        aggregate(building, storey, "building-storey");
    }

    void contain(int product) { require(storey>0); contained_products[storey].push_back(product); }

    int rigid_placement(const SiteRigidTransform& pose, int parent=0) {
        const auto& t=pose.translation_m;
        const auto point=builder.add("IFCCARTESIANPOINT","("+real_text(t.x)+","+real_text(t.y)+","+real_text(t.z)+")");
        const auto x=builder.add("IFCDIRECTION","("+real_text(std::cos(pose.rotation_radians))+","+
            real_text(std::sin(pose.rotation_radians))+",0.)");
        const auto axis=builder.add("IFCAXIS2PLACEMENT3D",ref(point)+","+ref(z_direction)+","+ref(x));
        return builder.add("IFCLOCALPLACEMENT",(parent ? ref(parent) : "$")+","+ref(axis));
    }

    std::string root(std::string_view id, std::string_view name, std::string_view description = {}) {
        return step_string(guid_for(id, ++ordinal), limits) + "," + ref(owner_history) +
            "," + step_string(name, limits) + "," + (description.empty() ? "$" : step_string(description, limits));
    }

    void aggregate(int parent, int child, std::string_view id) {
        builder.add("IFCRELAGGREGATES", root(id, "") + "," + ref(parent) + ",(" + ref(child) + ")");
    }
};

void retain_properties(const Entity& input, int product_id, ExportContext& context,
                       std::vector<IfcProjectDiagnostic>& diagnostics) {
    auto entity=input;
    if (context.authored_entity && input.id==context.authored_entity->id &&
        context.presentation.source_frame.mode!=SiteFrameMode::world && !input.properties.contains("native_entity")) {
        const auto& source=*context.authored_entity;
        entity.properties["_vertex_ifc_site_source"]={{"version",1},{"id",source.id},{"type",source.type},
            {"required",source.required},{"properties",source.properties},{"extensions",source.extensions},
            {"property_id",context.presentation.source_frame.property_id},
            {"building_id",context.presentation.source_frame.building_id},
            {"translation_m",{context.presentation.forward.translation_m.x,context.presentation.forward.translation_m.y,
                context.presentation.forward.translation_m.z}},
            {"rotation_radians",context.presentation.forward.rotation_radians}};
    }
    std::size_t charge = 0;
    try { charge = metadata_charge(entity.properties); }
    catch (const std::invalid_argument&) {
        add_diagnostic(diagnostics, entity.id, entity.type, "vertex_properties_not_exported");
        return;
    }
    if (charge > kMaximumRetainedMetadataCharge - context.retained_metadata_charge) {
        add_diagnostic(diagnostics, entity.id, entity.type, "vertex_properties_not_exported");
        return;
    }
    const auto payload = entity.properties.dump(-1, ' ', true);
    // split_top_level bounds the whole IFCTEXT('...') field. Reserve its
    // eleven bytes and worst-case apostrophe doubling, not just decoded text.
    const auto chunk_size = context.limits.max_string_bytes > 11
        ? (context.limits.max_string_bytes - 11) / 2 : 0;
    if (payload.size() > chunk_size) {
        const auto native=entity.properties.find("native_entity");
        const bool retained_room=native!=entity.properties.end() && native->is_object() &&
            native->value("type",std::string{})=="room_boundary" && native->contains("extensions") &&
            native->at("extensions").is_object() && native->at("extensions").contains("physical_wall_room");
        const auto retained_type = native != entity.properties.end() && native->is_object()
            ? native->value("type", std::string{}) : std::string{};
        // Organization and import receipts are inert source descriptors, not
        // active geometry. Preserve their complete metadata under the same
        // bounded, hashed carrier, including when an ifc_reference reuses it.
        const bool retained_provenance = retained_type == "property" || retained_type == "building" ||
            retained_type == "floor" || retained_type == "annotation_state" || retained_type == "ifc_source";
        if (((entity.type == "room_boundary" && entity.extensions.contains("physical_wall_room")) || retained_room ||
             retained_provenance || retained_type=="corner_window" ||
             (retained_type=="opening" && native->contains("properties") && native->at("properties").contains("corner_window_id")) ||
             entity.type=="assembly_instance" || entity.type=="terrain_surface" ||
             entity.properties.contains("_vertex_ifc_corner_window") || entity.properties.contains("_vertex_ifc_corner_cut") ||
             entity.properties.contains("_vertex_ifc_assembly_profile") ||
             entity.properties.contains("_vertex_ifc_site_source") || entity.properties.contains("_vertex_ifc_join") ||
             ((entity.type == "roof" || entity.type == "room" || entity.type == "stair" || entity.type == "railing") && entity.properties.contains("_vertex_ifc_entity"))) &&
            context.limits.max_string_bytes >= 512 && payload.size() <= 8*1024*1024) {
            const auto chunks = (payload.size() + chunk_size - 1) / chunk_size;
            if (chunks <= 4096) {
                const Json manifest{{"version",1},{"chunks",chunks},{"bytes",payload.size()},
                    {"sha256",sha256_hex(std::as_bytes(std::span(payload.data(),payload.size())))}};
                const auto header = context.builder.add("IFCPROPERTYSINGLEVALUE",
                    "'MetadataManifest',$,IFCTEXT(" + step_string(manifest.dump(),context.limits) + "),$");
                std::string property_ids = ref(header);
                for (std::size_t i = 0; i < chunks; ++i) {
                    const auto property = context.builder.add("IFCPROPERTYSINGLEVALUE",
                        step_string("PropertiesChunk:"+std::to_string(i),context.limits)+",$,IFCTEXT(" +
                        step_string(std::string_view(payload).substr(i*chunk_size,chunk_size),context.limits) + "),$");
                    property_ids += ',' + ref(property);
                }
                const auto pset = context.builder.add("IFCPROPERTYSET",
                    context.root("properties:"+entity.id,"Pset_VertexExchange_v2") + ",("+property_ids+")");
                context.builder.add("IFCRELDEFINESBYPROPERTIES",
                    context.root("property-link:"+entity.id,"") + ",("+ref(product_id)+"),"+ref(pset));
                context.retained_metadata_charge += charge;
                return;
            }
        }
        add_diagnostic(diagnostics, entity.id, entity.type, "vertex_properties_not_exported");
        return;
    }
    const auto property = context.builder.add("IFCPROPERTYSINGLEVALUE",
        "'Properties',$,IFCTEXT(" + step_string(payload, context.limits) + "),$");
    const auto pset = context.builder.add("IFCPROPERTYSET",
        context.root("properties:" + entity.id, "Pset_VertexExchange_v1") + ",(" + ref(property) + ")");
    context.builder.add("IFCRELDEFINESBYPROPERTIES",
        context.root("property-link:" + entity.id, "") + ",(" + ref(product_id) + ")," + ref(pset));
    context.retained_metadata_charge += charge;
}

void export_native_reference(const Entity& entity, ExportContext& context,
                             std::vector<IfcProjectDiagnostic>& diagnostics) {
    const auto product = context.builder.add("IFCBUILDINGELEMENTPROXY",
        context.root("reference:" + entity.id, entity.id) + "," + step_string(entity.type, context.limits) +
        "," + ref(context.placement) + ",$,$,.NOTDEFINED.");
    context.contain(product);
    auto retained = entity;
    // An imported reference already carries the original bounded native payload.
    // Reuse it verbatim so repeated export/import cycles neither grow a recursive
    // carrier envelope nor cross the retention limit for unchanged content.
    const auto prior = entity.extensions.find("ifc_vertex_properties");
    if (entity.type == "ifc_reference" && prior != entity.extensions.end() && prior->is_object()) {
        retained.properties = *prior;
    } else {
        retained.properties = Json{{"native_entity", {{"id", entity.id}, {"type", entity.type},
            {"required", entity.required}, {"properties", entity.properties}, {"extensions", entity.extensions}}}};
    }
    retain_properties(retained, product, context, diagnostics);
    add_diagnostic(diagnostics, entity.id, entity.type, "native_reference_only");
}

void export_spatial_hierarchy(const DocumentSnapshot& document, ExportContext& context,
    std::vector<IfcProjectDiagnostic>& diagnostics) {
    const auto organization=organize_project(document);
    for (const auto kind : {"property","building","floor"})
        for (const auto& [id,e]:document.entities()) {
            if (e.type!=kind || context.inactive_design_ids.contains(id)) continue;
            try {
                const auto& p=context.site_placements.at(id);
                const auto name=e.properties.value("name",id);
                const auto& node=organization.nodes.at(id);
                require(node.issues.empty());
                int parent=context.project, parent_placement=0;
                SiteRigidTransform pose=p.forward;
                double elevation=0;
                if (e.type!="property") {
                    const auto parent_id=e.type=="building" ? p.drawing_context.property_id : p.drawing_context.building_id;
                    require(context.spatial_ids.contains(parent_id));
                    parent=context.spatial_ids.at(parent_id); parent_placement=context.spatial_placements.at(parent_id);
                    const auto parent_pose=context.site_placements.at(parent_id).forward;
                    pose=compose_site_transforms(inverse_site_transform(parent_pose),p.forward);
                    if (e.type=="floor" && e.properties.contains("vertical_level_binding")) {
                        const auto binding=VerticalLevelBinding::from_json(e.properties.at("vertical_level_binding"));
                        const auto& graph=document.entities().at(binding.graph_entity_id);
                        require(graph.type=="vertical_levels");
                        const auto levels=VerticalLevelGraph::from_json(graph.properties.at("model"));
                        const auto level=std::find_if(levels.levels().begin(),levels.levels().end(),[&](const auto& value){
                            return value.id==binding.level_id;
                        });
                        require(level!=levels.levels().end()); elevation=level->elevation_m;
                        pose.translation_m.z+=elevation;
                    }
                }
                const auto placement=context.rigid_placement(pose,parent_placement);
                const auto product=context.builder.add(e.type=="property" ? "IFCSITE" : e.type=="building" ? "IFCBUILDING" : "IFCBUILDINGSTOREY",
                    context.root("spatial:"+id,name)+",$,"+ref(placement)+",$,$,.ELEMENT.,"+
                    (e.type=="property" ? "$,$,$,$,$" : e.type=="building" ? "$,$,$" : real_text(elevation)));
                context.spatial_ids[id]=product; context.spatial_placements[id]=placement;
                context.aggregate(parent,product,"spatial-parent:"+id);
            } catch (const std::exception&) {
                add_diagnostic(diagnostics,id,e.type,"site_spatial_hierarchy_not_exported");
            }
        }
}

void export_wall_construction(const Entity& entity, int product, ExportContext& context,
                              std::vector<IfcProjectDiagnostic>& diagnostics) {
    // The native model has occurrence layer stacks, not a shared wall-type catalog.
    // Give each construction its own type rather than invent shared type identity.
    const auto type = context.builder.add("IFCWALLTYPE",
        context.root("wall-type:" + entity.id, entity.id + " construction") +
        ",$,$,$,$,$,.NOTDEFINED.");
    context.builder.add("IFCRELDEFINESBYTYPE",
        context.root("wall-type-link:" + entity.id, "") + ",(" + ref(product) + ")," + ref(type));
    const auto layers = entity.properties.contains("layers")
        ? parse_wall_layers(entity.properties.at("layers"), entity.properties.at("thickness_m").get<double>())
        : std::vector<WallLayer>{};
    if (layers.empty()) {
        if (entity.properties.contains("material_assignment")) {
            const auto& assignment = entity.properties.at("material_assignment");
            const auto material = context.builder.add("IFCMATERIAL",
                step_string(assignment.at("material_id").get<std::string>(), context.limits) + "," +
                step_string("Native catalog: " + assignment.at("catalog_id").get<std::string>(), context.limits) + ",$");
            context.builder.add("IFCRELASSOCIATESMATERIAL",
                context.root("wall-material:" + entity.id, "") + ",(" + ref(product) + "," + ref(type) + ")," + ref(material));
        }
        return;
    }
    if (entity.properties.contains("material_assignment"))
        add_diagnostic(diagnostics, entity.id, entity.type, "wall_overall_material_retained_with_layers");
    std::string layer_list;
    for (const auto& layer : layers) {
        std::string material = "$";
        if (layer.material) {
            const auto id = context.builder.add("IFCMATERIAL",
                step_string(layer.material->material_id, context.limits) + "," +
                step_string("Native catalog: " + layer.material->catalog_id, context.limits) + ",$");
            material = ref(id);
        }
        const auto id = context.builder.add("IFCMATERIALLAYER", material + "," +
            real_text(layer.thickness) + ",$," + step_string(layer.id, context.limits) + ",$,$,$");
        if (!layer_list.empty()) layer_list += ',';
        layer_list += ref(id);
    }
    const auto set = context.builder.add("IFCMATERIALLAYERSET", "(" + layer_list + ")," +
        step_string(entity.id + " layers", context.limits) + ",$");
    // Direct layer-set assignment describes construction without claiming a
    // local material usage axis for the world-coordinate body representation.
    context.builder.add("IFCRELASSOCIATESMATERIAL",
        context.root("wall-material:" + entity.id, "") + ",(" + ref(product) + "," + ref(type) + ")," + ref(set));
    add_diagnostic(diagnostics, entity.id, entity.type,
                   "wall_layer_placement_not_exported");
}

Wall native_wall(const Entity& entity, const std::vector<const Entity*>& openings = {}) {
    auto normalized = entity;
    if (!normalized.properties.contains("elevation_m") && !normalized.properties.contains("elevation"))
        normalized.properties["elevation_m"] = 0.0;
    Wall wall;
    std::string error;
    require(read_document_wall(normalized, openings, wall, error));
    // This body carrier remains one wall mesh. The retained layer metadata
    // and material associations are exported separately.
    wall.layers.clear();
    validate_wall_semantics(wall);
    return wall;
}

HostedOpening native_opening(const Entity& entity) {
    const auto scalar=[&](const char* canonical,const char* legacy) {
        const auto& p=entity.properties;
        const auto value=p.at(p.contains(canonical) ? canonical : legacy).get<double>();
        require(std::isfinite(value));
        if (p.contains(canonical) && p.contains(legacy)) require(p.at(legacy).get<double>()==value);
        return value;
    };
    return {entity.id,scalar("offset_m","offset"),scalar("width_m","width"),
        scalar("sill_m","sill"),scalar("height_m","height")};
}

std::optional<DoorOperation> native_operation(const Entity& entity) {
    if (!entity.properties.contains("door_operation")) return std::nullopt;
    return decode_door_operation(entity.properties.at("door_operation"));
}

std::string door_operation_enum(const std::optional<DoorOperation>& operation) {
    if (!operation) return ".USERDEFINED.";
    if (operation->kind == DoorOperationKind::double_hinged) return ".DOUBLE_DOOR_SINGLE_SWING.";
    // A rigid panel pivoting about its top is described explicitly, without
    // claiming an IFC standard sliding or vertical-axis swing operation.
    if (operation->kind == DoorOperationKind::overhead_tilt_up) return ".USERDEFINED.";
    // This profile has one movable and one fixed panel; DOUBLE_DOOR_SLIDING
    // instead specifies two movable panels. Retain an explicit description.
    if (operation->kind == DoorOperationKind::sliding) return ".USERDEFINED.";
    if (uses_door_opening_fraction(operation->kind)) return ".USERDEFINED.";
    // IfcDoorTypeOperationEnum defines hinge side while looking along local +Y.
    // fill_frame makes +Y the swing side, reversing +X for native right swings.
    // https://standards.buildingsmart.org/IFC/RELEASE/IFC4/ADD2_TC1/HTML/schema/ifcsharedbldgelements/lexical/ifcdoortypeoperationenum.htm
    return operation->hinge_at_end == operation->swing_left
        ? ".SINGLE_SWING_RIGHT." : ".SINGLE_SWING_LEFT.";
}

std::string window_partition_enum(const OpeningAssembly& profile) {
    // IFC partition describes panel arrangement, independently of panel operation.
    switch (profile.window_layout) {
    case WindowLayoutKind::double_fixed: case WindowLayoutKind::sliding:
        return ".DOUBLE_PANEL_VERTICAL.";
    // The horizontal partition is the meeting line between the upper/lower
    // panes in elevation, independently of their vertical travel.
    // https://standards.buildingsmart.org/IFC/RELEASE/IFC4/ADD2_TC1/HTML/schema/ifcsharedbldgelements/lexical/ifcwindowtypepartitioningenum.htm
    case WindowLayoutKind::double_hung: return ".DOUBLE_PANEL_HORIZONTAL.";
    case WindowLayoutKind::triple_fixed: return ".TRIPLE_PANEL_VERTICAL.";
    case WindowLayoutKind::bay: case WindowLayoutKind::bow: return ".USERDEFINED.";
    case WindowLayoutKind::fixed: case WindowLayoutKind::casement: case WindowLayoutKind::awning: return ".SINGLE_PANEL.";
    }
    throw std::invalid_argument("Unknown window layout");
}

std::string window_partition_label(const OpeningAssembly& profile,
                                   const IfcExchangeLimits& limits) {
    // IFC4 permits a partition label only with USERDEFINED. The bay has
    // three projecting facets, rather than three panels in one plane.
    // https://standards.buildingsmart.org/IFC/RELEASE/IFC4/ADD2_TC1/HTML/schema/ifcsharedbldgelements/lexical/ifcwindow.htm
    if (profile.window_layout == WindowLayoutKind::bay) return step_string("BAY_WINDOW", limits);
    if (profile.window_layout == WindowLayoutKind::bow) return step_string("FIVE_PANEL_BOW_WINDOW", limits);
    return "$";
}

std::string door_operation_label(const std::optional<DoorOperation>& operation,
                                 const IfcExchangeLimits& limits) {
    // IFC4 permits this label only with USERDEFINED. NOTDEFINED would describe
    // a lining with no panel, while this native profile contains a closed leaf.
    // https://standards.buildingsmart.org/IFC/RELEASE/IFC4/ADD2_TC1/HTML/schema/ifcsharedbldgelements/lexical/ifcdoor.htm
    if (operation && operation->kind == DoorOperationKind::sliding)
        return step_string("Two-track sliding door; one fixed panel", limits);
    if (operation && operation->kind == DoorOperationKind::overhead_tilt_up)
        return step_string("OVERHEAD_TILT_UP", limits);
    if (operation && operation->kind == DoorOperationKind::barn_sliding)
        return step_string("Surface-track barn door; one full-width sliding panel", limits);
    if (operation && operation->kind == DoorOperationKind::pocket_sliding)
        return step_string("Pocket door; one panel retracts into an adjacent partial-depth wall cavity", limits);
    if (operation && operation->kind == DoorOperationKind::bifold)
        return step_string("Bifold door; two coupled leaves and one sliding endpoint", limits);
    if (operation && operation->kind == DoorOperationKind::double_bifold)
        return step_string("Four-panel bifold door; mirrored coupled pairs", limits);
    return operation ? "$" : step_string("Closed leaf; hinge and swing unspecified", limits);
}

#ifdef SKETCH_IFC_NATIVE_GEOMETRY
RigidFrame fill_frame(const Wall& wall, const HostedOpening& opening,
                      const std::optional<DoorOperation>& operation) {
    const auto span = hosted_opening_span(wall.baseline, opening.offset, opening.width);
    const double length = std::hypot(span.end.x-span.start.x, span.end.y-span.start.y);
    require(length > kTolerance && std::isfinite(length));
    const bool reverse = operation && !operation->swing_left;
    const auto origin = reverse ? span.end : span.start;
    const double sign = reverse ? -1.0 : 1.0;
    RigidFrame frame{{origin.x, origin.y, wall.elevation + opening.sill},
        {sign*(span.end.x-span.start.x)/length, sign*(span.end.y-span.start.y)/length}};
    require(bounded_point(frame.origin));
    return frame;
}

double fill_overall_width(const Wall& wall, const HostedOpening& opening,
                          const RigidFrame& frame) {
    // IFC OverallWidth spans the opening body along local X. Native curved
    // opening.width instead measures stations along the directed host arc.
    const auto span = hosted_opening_span(wall.baseline, opening.offset, opening.width);
    auto footprint = wall_plan_footprint(span, {}, wall.thickness);
    const auto local = [&](Vec2 point) -> Vec2 {
        const double dx=point.x-frame.origin.x, dy=point.y-frame.origin.y;
        return {dx*frame.x.x+dy*frame.x.y,-dx*frame.x.y+dy*frame.x.x};
    };
    for (auto& segment : footprint) {
        segment.start=local(segment.start); segment.end=local(segment.end);
        // A proper rigid rotation preserves each directed arc sweep.
    }
    const auto bounds = boundary_bounds(footprint);
    const double width = bounds.maximum.x-bounds.minimum.x;
    require(std::isfinite(width) && width>kTolerance && width<=1e12);
    return width;
}

int fill_placement(const RigidFrame& frame, ExportContext& context) {
    const auto origin = context.builder.add("IFCCARTESIANPOINT", "(" +
        real_text(frame.origin.x) + "," + real_text(frame.origin.y) + "," + real_text(frame.origin.z) + ")");
    const auto x = context.builder.add("IFCDIRECTION", "(" + real_text(frame.x.x) + "," + real_text(frame.x.y) + ",0.)");
    const auto axis = context.builder.add("IFCAXIS2PLACEMENT3D", ref(origin) + "," + ref(context.z_direction) + "," + ref(x));
    return context.builder.add("IFCLOCALPLACEMENT", ref(context.placement) + "," + ref(axis));
}

int mesh_shape(const std::vector<IfcNativeMesh>& meshes, ExportContext& context,
    std::vector<int>* mesh_items = nullptr) {
    std::string items;
    for (const auto& mesh : meshes) {
        require(mesh.vertices.size() <= context.limits.max_mesh_vertices - context.mesh_vertices &&
                mesh.triangles.size() <= context.limits.max_mesh_triangles - context.mesh_triangles);
        context.mesh_vertices += mesh.vertices.size();
        context.mesh_triangles += mesh.triangles.size();
        std::string coordinates = "(";
        for (const auto& point : mesh.vertices) {
            if (coordinates.size() > 1) coordinates += ',';
            coordinates += "(" + real_text(point[0]) + "," + real_text(point[1]) + "," + real_text(point[2]) + ")";
        }
        coordinates += ')';
        const auto points = context.builder.add("IFCCARTESIANPOINTLIST3D", std::move(coordinates));
        std::string indices = "(";
        for (const auto& triangle : mesh.triangles) {
            if (indices.size() > 1) indices += ',';
            indices += "(" + std::to_string(triangle[0] + 1) + "," +
                std::to_string(triangle[1] + 1) + "," + std::to_string(triangle[2] + 1) + ")";
        }
        indices += ')';
        const auto item = context.builder.add("IFCTRIANGULATEDFACESET",
            ref(points) + ",$,.T.," + indices + ",$");
        if (mesh_items) mesh_items->push_back(item);
        if (!items.empty()) items += ',';
        items += ref(item);
    }
    require(!items.empty());
    const auto representation = context.builder.add("IFCSHAPEREPRESENTATION",
        ref(context.representation_context) + ",'Body','Tessellation',(" + items + ")");
    return context.builder.add("IFCPRODUCTDEFINITIONSHAPE", "$,$,(" + ref(representation) + ")");
}

Entity mesh_metadata(const Entity& entity, std::string_view role) {
    auto retained = entity;
    retained.properties["_vertex_ifc_mesh"] = {{"version", 1}, {"role", role},
        {"max_deviation_m", ifc_native_mesh_deviation_m}};
    return retained;
}

bool roof_has_skylights(const Json& properties) {
    const auto openings = properties.find("roof_openings");
    return openings != properties.end() && openings->is_array() &&
        std::any_of(openings->begin(), openings->end(), [](const Json& row) {
            return row.is_object() && row.contains("skylight");
        });
}

Json export_roof_skylights(const Entity& roof, int product, ExportContext& context,
    std::vector<IfcProjectDiagnostic>& diagnostics) {
    Json manifest = Json::array();
    if (!roof_has_skylights(roof.properties)) return manifest;
    require(roof.properties.at("version") == 3 || roof.properties.at("version") == 4);
    const auto& openings = roof.properties.at("roof_openings");
    require(openings.size() <= 256);
    // Bound complete child construction before repeated decoding/booleans.
    context.native_work.charge(openings.size() * 20);
    for (const auto& row : openings) if (row.contains("skylight")) {
        context.native_work.charge(openings.size() * 3);
        for (int i = 0; i < 3; ++i) context.native_work.charge_cross(openings.size());
    }
    for (const auto& row : openings) {
        if (!row.contains("skylight")) continue;
        const auto id = row.at("id").get<std::string>();
        const auto key = roof.id + ":" + id;
        const auto void_shape = mesh_shape(ifc_native_roof_void_mesh(roof, id,
            context.limits.max_mesh_vertices - context.mesh_vertices,
            context.limits.max_mesh_triangles - context.mesh_triangles), context);
        const auto void_product = context.builder.add("IFCOPENINGELEMENT",
            context.root("roof-void:" + key, id) + ",$," + ref(context.placement) + "," +
            ref(void_shape) + ",$,.OPENING.");
        context.builder.add("IFCRELVOIDSELEMENT", context.root("roof-voids:" + key, "") +
            "," + ref(product) + "," + ref(void_product));
        const auto fill_shape = mesh_shape(ifc_native_roof_skylight_mesh(roof, id,
            context.limits.max_mesh_vertices - context.mesh_vertices,
            context.limits.max_mesh_triangles - context.mesh_triangles), context);
        // IFC4 defines SKYLIGHT for a window in a sloped building element.
        // https://standards.buildingsmart.org/IFC/RELEASE/IFC4/ADD2_TC1/HTML/schema/ifcsharedbldgelements/lexical/ifcwindowtypeenum.htm
        // Overall dimensions are optional: the physical sloped body is exact,
        // while the authored aperture dimensions measure the horizontal plan.
        const auto fill_product = context.builder.add("IFCWINDOW",
            context.root("roof-skylight:" + key, id + " skylight") + ",$," + ref(context.placement) +
            "," + ref(fill_shape) + ",$,$,$,.SKYLIGHT.,.SINGLE_PANEL.,$");
        context.builder.add("IFCRELFILLSELEMENT", context.root("roof-fills:" + key, "") +
            "," + ref(void_product) + "," + ref(fill_product));
        context.contain(fill_product);
        for (const auto& [child_product, role] :
            {std::pair{void_product, "roof_void"}, std::pair{fill_product, "roof_skylight"}}) {
            Entity child{key, "ifc_reference", Json::object()};
            child = mesh_metadata(child, role);
            child.properties["_vertex_ifc_roof_child"] = {{"version",1},{"roof_product",product},{"opening",row}};
            retain_properties(child, child_product, context, diagnostics);
        }
        manifest.push_back({{"opening_id",id},{"void_product",void_product},{"fill_product",fill_product}});
    }
    return manifest;
}

void export_native_join(const DocumentSnapshot& document, const Entity& entity,
    ExportContext& context, std::vector<IfcProjectDiagnostic>& diagnostics) {
    const auto checkpoint = context.builder.checkpoint();
    const auto ordinal = context.ordinal, vertices = context.mesh_vertices,
        triangles = context.mesh_triangles, metadata_bytes = context.retained_metadata_charge;
    const auto diagnostic_count = diagnostics.size();
    const auto contained_before = context.contained_products;
    try {
        context.builder.bounded_add(true);
        const bool walls = entity.type == "wall_join";
        const auto ids = walls ? parse_wall_join(entity.properties, entity.id).wall_ids
                               : parse_roof_join(entity.properties, entity.id).roof_ids;
        // Reserve aggregate boolean work before OCCT sees any source geometry.
        // Failed candidates retain their work charge to bound repeated failures.
        context.join_work.charge(ids.size());
        std::vector<Entity> resolved;
        std::vector<Wall> decoded;
        Json sources = Json::array(), openings = Json::array();
        for (const auto& id : ids) {
            const auto& source = document.entities().at(id);
            require(!context.inactive_design_ids.contains(id));
            require(source.type == (walls ? "wall" : "roof"));
            const auto& placement = context.site_placements.at(id);
            require(placement.source_frame == context.presentation.source_frame &&
                placement.drawing_context.property_id == context.presentation.drawing_context.property_id &&
                placement.drawing_context.building_id == context.presentation.drawing_context.building_id);
            resolved.push_back(resolve_vertical_placement(document, source));
            sources.push_back({{"id", source.id}, {"type", source.type}, {"required", source.required},
                {"properties", source.properties}, {"extensions", source.extensions},
                {"resolved_properties", resolved.back().properties},
                {"physical_context", {{"property_id",placement.drawing_context.property_id},
                    {"building_id",placement.drawing_context.building_id},{"floor_id",placement.drawing_context.floor_id},
                    {"layer_id",placement.drawing_context.layer_id},{"level_id",placement.drawing_context.level_id}}}});
            if (walls) {
                const auto& hosted = context.hosted_openings[id];
                for (const auto* opening : hosted)
                    openings.push_back({{"id", opening->id}, {"type", opening->type}, {"required", opening->required},
                        {"properties", opening->properties}, {"extensions", opening->extensions}});
                Wall wall;
                std::string error;
                require(read_document_wall(resolved.back(), hosted, wall, error));
                decoded.push_back(std::move(wall));
            }
        }
        const auto geometry = walls
            ? ifc_native_wall_join_mesh(parse_wall_join(entity.properties, entity.id), decoded,
                context.limits.max_mesh_vertices - vertices, context.limits.max_mesh_triangles - triangles)
            : ifc_native_roof_join_mesh(parse_roof_join(entity.properties, entity.id), resolved,
                context.limits.max_mesh_vertices - vertices, context.limits.max_mesh_triangles - triangles);
        require(!geometry.regions.empty() && std::isfinite(geometry.net_volume_m3) && geometry.net_volume_m3 > 0);
        std::vector<IfcNativeMesh> meshes;
        Json regions = Json::array();
        std::vector<std::optional<Json>> assignments;
        std::vector<std::optional<std::string>> colors;
        std::vector<std::pair<std::size_t, std::size_t>> mesh_ranges;
        for (const auto& region : geometry.regions) {
            const auto member = std::find(ids.begin(), ids.end(), region.source_id);
            require(member != ids.end());
            const auto i = static_cast<std::size_t>(member - ids.begin());
            const auto& binding = entity.properties.contains("material_assignment") ? entity : resolved[i];
            std::optional<Json> assignment;
            std::optional<std::string> color;
            if (region.layer_id && !entity.properties.contains("material_assignment")) {
                const auto& layers = resolved[i].properties.at("layers");
                const auto layer = std::find_if(layers.begin(), layers.end(), [&](const Json& candidate) {
                    return candidate.at("id").get<std::string>() == *region.layer_id;
                });
                require(layer != layers.end());
                if (layer->contains("material_assignment")) assignment = layer->at("material_assignment");
            } else if (binding.properties.contains("material_assignment"))
                assignment = binding.properties.at("material_assignment");
            if (assignment) {
                const auto& catalog = document.entities().at(assignment->at("catalog_id").get<std::string>());
                require(catalog.type == "assembly_model");
                const auto model = AssemblyModel::from_json(catalog.properties.at("model"));
                const auto material = std::find_if(model.materials().begin(), model.materials().end(), [&](const auto& candidate) {
                    return candidate.id == assignment->at("material_id").get<std::string>();
                });
                require(material != model.materials().end());
                color = material->color_srgb;
            }
            assignments.push_back(assignment); colors.push_back(color);
            mesh_ranges.emplace_back(meshes.size(), region.meshes.size());
            meshes.insert(meshes.end(), region.meshes.begin(), region.meshes.end());
            regions.push_back({{"source_id", region.source_id}, {"authored_priority", i},
                {"layer_id", region.layer_id ? Json(*region.layer_id) : Json(nullptr)},
                {"gross_volume_m3", region.gross_volume_m3}, {"net_volume_m3", region.net_volume_m3},
                {"first_mesh", mesh_ranges.back().first}, {"mesh_count", region.meshes.size()},
                {"material_assignment", assignment ? *assignment : Json(nullptr)},
                {"color_srgb", color ? Json(*color) : Json(nullptr)}});
        }
        std::vector<int> items;
        const auto shape = mesh_shape(meshes, context, &items);
        const auto product = context.builder.add(walls ? "IFCWALL" : "IFCROOF",
            context.root(entity.id, entity.id) + ",$," + ref(context.placement) + "," + ref(shape) + ",$,.NOTDEFINED.");
        auto retained = mesh_metadata(entity, entity.type);
        if (!walls) {
            Json children = Json::array();
            for (const auto& roof : resolved) {
                const auto manifest = export_roof_skylights(roof, product, context, diagnostics);
                if (!manifest.empty()) children.push_back({{"roof_id",roof.id},{"openings",manifest}});
            }
            if (!children.empty()) retained.properties["_vertex_ifc_roof_join_skylights"] = std::move(children);
        }
        retained.properties["_vertex_ifc_join"] = {{"version", 1}, {"native_entity", {
            {"id", entity.id}, {"type", entity.type}, {"required", entity.required},
            {"properties", entity.properties}, {"extensions", entity.extensions}}},
            {"members", std::move(sources)}, {"hosted_openings", std::move(openings)},
            {"regions", std::move(regions)}, {"net_volume_m3", geometry.net_volume_m3},
            {"priority", "earlier_member_owns_overlap"}};
        retain_properties(retained, product, context, diagnostics);
        require(diagnostics.size() == diagnostic_count); // complete source or no physical occurrence
        std::string constituents;
        for (std::size_t i = 0; i < geometry.regions.size(); ++i) {
            const auto& region = geometry.regions[i];
            if (!assignments[i] || region.meshes.empty()) continue;
            const auto& assignment = *assignments[i];
            const auto material = context.builder.add("IFCMATERIAL",
                step_string(assignment.at("material_id").get<std::string>(), context.limits) + "," +
                step_string("Native catalog: " + assignment.at("catalog_id").get<std::string>(), context.limits) + ",$");
            const auto constituent = context.builder.add("IFCMATERIALCONSTITUENT",
                step_string(Json{{"source_id",region.source_id},{"layer_id",region.layer_id ? Json(*region.layer_id) : Json(nullptr)}}.dump(),
                    context.limits) + ",$," + ref(material) + "," +
                real_text(region.net_volume_m3 / geometry.net_volume_m3) + ",$");
            if (!constituents.empty()) constituents += ',';
            constituents += ref(constituent);
            if (colors[i]) {
                const auto& color = *colors[i];
                require(color.size() == 7 && color[0] == '#');
                const auto channel = [&](std::size_t index) {
                    unsigned value{};
                    const auto parsed = std::from_chars(color.data() + index, color.data() + index + 2, value, 16);
                    require(parsed.ec == std::errc{} && parsed.ptr == color.data() + index + 2);
                    return real_text(value / 255.0);
                };
                const auto rgb = context.builder.add("IFCCOLOURRGB", "$," + channel(1) + ',' + channel(3) + ',' + channel(5));
                const auto surface = context.builder.add("IFCSURFACESTYLESHADING", ref(rgb) + ",$");
                const auto style = context.builder.add("IFCSURFACESTYLE", "$,.BOTH.,(" + ref(surface) + ")");
                const auto range = mesh_ranges[i];
                for (std::size_t mesh = range.first; mesh < range.first + range.second; ++mesh)
                    context.builder.add("IFCSTYLEDITEM", ref(items.at(mesh)) + ",(" + ref(style) + "),$");
            }
        }
        if (!constituents.empty()) {
            const auto set = context.builder.add("IFCMATERIALCONSTITUENTSET", "$,$,(" + constituents + ")");
            context.builder.add("IFCRELASSOCIATESMATERIAL", context.root("join-material:" + entity.id, "") +
                ",(" + ref(product) + ")," + ref(set));
        }
        const auto quantity = context.builder.add("IFCQUANTITYVOLUME", "'NetVolume',$,$," + real_text(geometry.net_volume_m3) + ",$");
        const auto quantities = context.builder.add("IFCELEMENTQUANTITY", context.root("join-quantity:" + entity.id,
            walls ? "Qto_WallBaseQuantities" : "Qto_RoofBaseQuantities") + ",$,(" + ref(quantity) + ")");
        context.builder.add("IFCRELDEFINESBYPROPERTIES", context.root("join-quantity-link:" + entity.id, "") +
            ",(" + ref(product) + ")," + ref(quantities));
        auto products = context.product_ids;
        products[entity.id] = product;
        for (const auto& id : ids) products[id] = product;
        auto contained = context.contained_products;
        require(context.storey > 0); contained[context.storey].push_back(product);
        context.product_ids.swap(products); context.contained_products.swap(contained);
        context.builder.bounded_add(checkpoint.bounded);
    } catch (const std::exception& error) {
        context.builder.rollback(checkpoint);
        context.ordinal = ordinal; context.mesh_vertices = vertices; context.mesh_triangles = triangles;
        context.retained_metadata_charge = metadata_bytes;
        context.contained_products = contained_before;
        diagnostics.resize(diagnostic_count);
        add_diagnostic(diagnostics, entity.id, entity.type,
            std::string_view(error.what()) == "ifc_mesh_budget_exceeded" ||
            std::string_view(error.what()) == "ifc_native_join_work_budget_exceeded"
                ? "native_join_budget_exceeded" : "native_join_geometry_not_representable");
    }
}

std::string roof_enum(const Json& properties) {
    const auto form = properties.value("form", std::string{});
    if (form == "sloped_roof_panel") return ".SHED_ROOF.";
    if (form == "gable_roof") return ".GABLE_ROOF.";
    if (form == "hip_roof") return ".HIP_ROOF.";
    return ".NOTDEFINED.";
}

bool detach_native_context(Json& properties) {
    bool detached = false;
    for (const auto* key : {"property_id", "building_id", "floor_id", "layer_id", "parent_id", "phase_id",
        "property_ids", "building_ids", "floor_ids", "layer_ids", "parent_ids", "phase_ids",
        "vertical_level_binding", "level_connection"})
        detached = properties.erase(key) != 0 || detached;
    const auto placement = properties.find("vertical_placement");
    if (placement != properties.end() && placement->is_object() &&
        placement->value("mode", std::string{}) == "level") {
        properties.erase(placement);
        detached = true;
    }
    return detached;
}

// Count untrusted work before the semantic decoder allocates topology or
// enters its pairwise landing checks. Hosted post bounds use a conservative
// path length; exact supported stations are validated by the canonical decoder.
std::size_t stair_railing_work(const Entity& entity, const Entity* host = nullptr) {
    try {
        return project_import_detail::native_stair_railing_work(entity, host);
    } catch (const std::exception&) {
        invalid();
    }
}

// Imported topology receives fresh live identities. Compare those schema-owned
// names by ordered canonical role without rewriting the retained source proof
// or arbitrary user/vendor fields that happen to contain the same strings.
std::map<std::string, std::string, std::less<>> stair_comparison_child_remap(
    const Json& captured, const Json& current) {
    std::map<std::string, std::string, std::less<>> result;
    if (!captured.is_object() || !current.is_object() ||
        (captured.value("version", 0) != 2 && captured.value("version", 0) != 3 && captured.value("version", 0) != 4) ||
        captured.value("version", 0) != current.value("version", 0) ||
        captured.value("form", std::string{}) != "multi_flight_stair" ||
        current.value("form", std::string{}) != "multi_flight_stair") return result;
    for (const auto* key : {"flights", "landings"}) {
        if (!captured.contains(key) || !current.contains(key) || !captured.at(key).is_array() ||
            !current.at(key).is_array() || captured.at(key).size() != current.at(key).size() ||
            captured.at(key).size() > 256) return {};
        for (std::size_t i = 0; i < captured.at(key).size(); ++i) {
            const auto& before = captured.at(key)[i]; const auto& after = current.at(key)[i];
            if (!before.is_object() || !after.is_object() || !before.contains("id") || !after.contains("id") ||
                !before.at("id").is_string() || !after.at("id").is_string()) return {};
            if (!result.emplace(before.at("id").get<std::string>(), after.at("id").get<std::string>()).second)
                return {};
        }
    }
    return result;
}

Entity stair_railing_metadata(const DocumentSnapshot& document, const Entity& resolved,
                             bool retain_source = true) {
    auto retained = mesh_metadata(resolved, resolved.type);
    const auto& authored = document.entities().at(resolved.id);
    const auto prior = authored.extensions.find("ifc_vertex_properties");
    if (retain_source && prior != authored.extensions.end() && prior->is_object() && prior->contains("_vertex_ifc_entity")) {
        auto active = *prior;
        active.erase("_vertex_ifc_mesh"); active.erase("_vertex_ifc_entity"); active.erase("_vertex_ifc_host");
        detach_native_context(active);
        active.erase("vertical_placement");
        auto current = resolved.properties;
        detach_native_context(current); current.erase("vertical_placement");
        auto current_extensions = authored.extensions;
        current_extensions.erase("ifc_source"); current_extensions.erase("ifc_vertex_properties");
        const auto& original_envelope = prior->at("_vertex_ifc_entity");
        const bool unchanged_extensions = original_envelope.is_object() && original_envelope.contains("extensions") &&
            original_envelope.at("extensions") == current_extensions;
        // Recovery deliberately admits a non-required live carrier. Preserve
        // the original source flag until the live carrier is explicitly made
        // required; comparing against that foreign flag would lose provenance
        // on an untouched import whose source was required.
        const bool unchanged_required = !authored.required;
        const bool unchanged_authority = !authored.properties.contains("vertical_placement") &&
            !authored.properties.contains("level_connection") && !authored.properties.contains("phase_id");
        if (resolved.type == "stair") {
            const auto remap = stair_comparison_child_remap(active, current);
            if (!remap.empty()) for (const auto* key : {"flights", "landings"})
                for (auto& child : active.at(key)) child["id"] = remap.at(child.at("id").get<std::string>());
        }
        bool unchanged_host = true;
        if (resolved.type == "railing" && active.contains("host") && authored.properties.contains("host")) {
            unchanged_host = false;
            auto& old_host = active["host"];
            const auto& new_host = authored.properties.at("host");
            const auto found = document.entities().find(new_host.at("stair_id").get<std::string>());
            if (found != document.entities().end() && found->second.extensions.contains("ifc_vertex_properties")) {
                const auto& proof = found->second.extensions.at("ifc_vertex_properties");
                unchanged_host = prior->contains("_vertex_ifc_host") && prior->at("_vertex_ifc_host") ==
                    stair_railing_metadata(document, resolve_vertical_placement(document,found->second)).properties;
                if (proof.contains("_vertex_ifc_entity") && proof.at("_vertex_ifc_entity").value("id", std::string{}) ==
                    old_host.value("stair_id", std::string{})) {
                    const auto remap = stair_comparison_child_remap(
                        proof.at("_vertex_ifc_entity").at("properties"), found->second.properties);
                    const auto remap_host_child = [&](const char* key) {
                        if (old_host.contains(key) && old_host.at(key).is_string()) {
                            const auto replacement = remap.find(old_host.at(key).get<std::string>());
                            if (replacement != remap.end()) old_host[key] = replacement->second;
                        }
                    };
                    if (active.value("version", 0) == 2 && current.value("version", 0) == 2 &&
                        active.value("form", std::string{}) == "stair_flight_railing" &&
                        current.value("form", std::string{}) == "stair_flight_railing") remap_host_child("flight_id");
                    else if (active.value("version", 0) == 3 && current.value("version", 0) == 3 &&
                        active.value("form", std::string{}) == "stair_landing_railing" &&
                        current.value("form", std::string{}) == "stair_landing_railing")
                        for (const auto* key : {"landing_id", "incoming_flight_id", "outgoing_flight_id"}) remap_host_child(key);
                    if (old_host.contains("flight_id") && old_host.at("flight_id") == old_host.at("stair_id"))
                        old_host["flight_id"] = found->second.id;
                    old_host["stair_id"] = found->second.id;
                }
            }
        }
        if (unchanged_host && unchanged_extensions && unchanged_required && unchanged_authority && active == current) {
            // An unchanged recovered carrier keeps its original captured
            // source and opaque context rather than wrapping imported IDs.
            retained.properties = *prior;
            return retained;
        }
    }
    auto extensions = authored.extensions;
    extensions.erase("ifc_source"); extensions.erase("ifc_vertex_properties");
    retained.properties["_vertex_ifc_entity"] = {{"version",1},{"id",authored.id},{"type",authored.type},
        {"required",authored.required},{"properties",authored.properties},{"extensions",std::move(extensions)}};
    return retained;
}

// A fresh rail proof names the live host/context/children. Its stair and sibling
// rails must therefore use that same live proof vocabulary in this export.
// Inspect each hosted member once, retaining only one flag per changed host;
// no geometry is constructed and immutable document evidence stays untouched.
std::set<std::string, std::less<>> fresh_stair_export_clusters(const DocumentSnapshot& document) {
    std::set<std::string, std::less<>> result;
    const auto fresh_authority = [](const Entity& entity) {
        return entity.required || entity.properties.contains("vertical_placement") ||
            entity.properties.contains("level_connection") || entity.properties.contains("phase_id");
    };
    for (const auto& [id, entity] : document.entities()) {
        (void)id;
        if (entity.type != "railing" || !entity.properties.is_object()) continue;
        const auto host = entity.properties.find("host");
        if (host == entity.properties.end() || !host->is_object()) continue;
        const auto stair_id = host->find("stair_id");
        if (stair_id == host->end() || !stair_id->is_string()) continue;
        const auto& host_id = stair_id->get_ref<const std::string&>();
        const auto stair = document.entities().find(host_id);
        if (stair == document.entities().end() || stair->second.type != "stair" || result.contains(host_id)) continue;
        const auto prior = entity.extensions.find("ifc_vertex_properties");
        if (prior != entity.extensions.end() && !fresh_authority(entity) && !fresh_authority(stair->second)) {
            try {
                // Authority above already requires new proof. For an eligible
                // detached import neither member has placement to resolve, so
                // comparison never needs a per-member organization traversal.
                if (stair_railing_metadata(document, entity).properties == *prior)
                    continue;
            } catch (const std::exception&) {
                // Ordinary native export still diagnoses malformed authority or
                // evidence. It must not leave another member using stale proof.
            }
        }
        result.insert(host_id);
    }
    return result;
}

void export_native_stair_or_railing(const DocumentSnapshot& document, const Entity& entity,
    ExportContext& context, std::vector<IfcProjectDiagnostic>& diagnostics) {
    try {
        std::optional<Entity> host;
        if (entity.type == "railing" && entity.properties.contains("host")) {
            const auto& h = entity.properties.at("host");
            require(h.is_object() && h.contains("stair_id") && h.at("stair_id").is_string());
            const auto found = document.entities().find(h.at("stair_id").get<std::string>());
            require(found != document.entities().end() && found->second.type == "stair");
            require(!context.inactive_design_ids.contains(found->first));
            host = resolve_vertical_placement(document, found->second);
        }
        const auto work = stair_railing_work(entity, host ? &*host : nullptr);
        context.native_work.charge(work);
        // Decode, native construction and final document admission may each
        // reconstruct topology. Reserve their repeated overlap work as well.
        for (int i=0; i<3; ++i) context.native_work.charge_cross(work);
        require(work <= std::min(context.limits.max_mesh_vertices - context.mesh_vertices,
            context.limits.max_mesh_triangles - context.mesh_triangles) / 64);
        const auto meshes = entity.type == "stair"
            ? ifc_native_stair_mesh(entity, work * 64, work * 64)
            : ifc_native_railing_mesh(entity, host ? &*host : nullptr, work * 64, work * 64);
        const auto shape = mesh_shape(meshes, context);
        const auto product = context.builder.add(entity.type == "stair" ? "IFCSTAIR" : "IFCRAILING",
            context.root(entity.id, entity.id) + ",$," + ref(context.placement) + "," + ref(shape) + ",$,.NOTDEFINED.");
        context.product_ids[entity.id] = product;
        if (host) context.railing_host_links.emplace_back(entity.id, host->id);
        else context.contain(product);
        const bool retain_source = !context.fresh_stair_proofs.contains(host ? host->id : entity.id);
        auto retained = stair_railing_metadata(document, entity, retain_source);
        if (host) retained.properties["_vertex_ifc_host"] = stair_railing_metadata(document, *host, retain_source).properties;
        retain_properties(retained, product, context, diagnostics);
    } catch (const std::exception&) {
        add_diagnostic(diagnostics, entity.id, entity.type, "native_stair_or_railing_geometry_not_representable");
    }
}

void export_native_roof_or_room(const DocumentSnapshot& document, const Entity& entity,
    ExportContext& context, std::vector<IfcProjectDiagnostic>& diagnostics) {
    const auto checkpoint = context.builder.checkpoint();
    const auto ordinal = context.ordinal, vertices = context.mesh_vertices,
        triangles = context.mesh_triangles, metadata_bytes = context.retained_metadata_charge;
    const auto products_before = context.product_ids;
    const auto contained_before = context.contained_products;
    const auto diagnostic_count = diagnostics.size();
    const bool manufactured = entity.type == "roof" && roof_has_skylights(entity.properties);
    try {
        if (manufactured) context.builder.bounded_add(true);
        const bool roof = entity.type == "roof";
        auto meshes = roof
            ? ifc_native_roof_mesh(entity, context.limits.max_mesh_vertices - context.mesh_vertices,
                context.limits.max_mesh_triangles - context.mesh_triangles)
            : ifc_native_room_mesh(entity, context.limits.max_mesh_vertices - context.mesh_vertices,
                context.limits.max_mesh_triangles - context.mesh_triangles);
        // World metre meshes use an identity occurrence placement. The native
        // bridge resolves no placement, so level offsets are applied once.
        const auto shape = mesh_shape(meshes, context);
        const auto product = context.builder.add(roof ? "IFCROOF" : "IFCSPACE",
            context.root(entity.id, entity.id) + ",$," + ref(context.placement) + "," + ref(shape) +
            (roof ? ",$," + roof_enum(entity.properties) : ",$,.ELEMENT.,.INTERNAL.,$"));
        context.product_ids[entity.id] = product;
        if (roof) context.contain(product);
        else context.aggregate(context.storey, product, "storey-space:" + entity.id);
        auto retained = mesh_metadata(entity, roof ? "roof" : "room");
        if (roof && roof_has_skylights(entity.properties)) {
            retained.properties["_vertex_ifc_mesh"]["version"] = 2;
            retained.properties["_vertex_ifc_roof_openings"] = export_roof_skylights(entity, product, context, diagnostics);
        }
        const auto& authored = document.entities().at(entity.id);
        auto extensions = authored.extensions;
        auto authored_properties = authored.properties;
        bool authored_required = authored.required;
        // Imported provenance is already retained below. Re-export must not
        // recursively wrap it, or overwrite human strings that resemble IDs.
        const auto prior = extensions.find("ifc_vertex_properties");
        if (prior != extensions.end() && prior->is_object() && prior->contains("_vertex_ifc_entity")) {
            const auto source = prior->at("_vertex_ifc_entity");
            if (source.is_object() && source.contains("extensions") && source.at("extensions").is_object()) {
                auto prior_active = *prior;
                prior_active.erase("_vertex_ifc_mesh"); prior_active.erase("_vertex_ifc_entity");
                prior_active.erase("_vertex_ifc_roof_openings");
                detach_native_context(prior_active);
                auto current_active = authored.properties;
                // Import assigns a destination hierarchy without changing the
                // captured physical source. Other authority edits remain live
                // differences and must produce a new source proof.
                for (const auto* key : {"property_id", "building_id", "floor_id", "layer_id"})
                    current_active.erase(key);
                if (!authored.required && prior_active == current_active &&
                    source.contains("properties") && source.at("properties").is_object()) {
                    // The resolved carrier must use the same source context
                    // as its reused envelope; leave no new destination fields
                    // beside the restored original hierarchy.
                    for (const auto* key : {"property_id", "building_id", "floor_id", "layer_id"})
                        retained.properties.erase(key);
                    authored_properties = source.at("properties");
                    if (source.contains("required") && source.at("required").is_boolean())
                        authored_required = source.at("required").get<bool>();
                    // Keep original context as resolved source metadata only.
                    // The next import compares this envelope, then detaches it.
                    auto detached = authored_properties;
                    detach_native_context(detached);
                    for (const auto& [key, value] : authored_properties.items())
                        if (!detached.contains(key)) retained.properties[key] = value;
                }
                extensions.erase("ifc_vertex_properties");
                extensions.erase("ifc_source");
                for (const auto* key : {"ifc_source", "ifc_vertex_properties"})
                    if (source.at("extensions").contains(key)) extensions[key] = source.at("extensions").at(key);
            }
        }
        retained.properties["_vertex_ifc_entity"] = {{"version",1},{"type",entity.type},
            {"required",authored_required},{"properties",std::move(authored_properties)},{"extensions",std::move(extensions)}};
        retain_properties(retained, product, context, diagnostics);
        if (manufactured) require(diagnostics.size() == diagnostic_count);
        context.builder.bounded_add(checkpoint.bounded);
    } catch (const std::exception& error) {
        if (manufactured) {
            context.builder.rollback(checkpoint);
            context.ordinal = ordinal; context.mesh_vertices = vertices; context.mesh_triangles = triangles;
            context.retained_metadata_charge = metadata_bytes;
            context.product_ids = products_before; context.contained_products = contained_before;
            diagnostics.resize(diagnostic_count);
        }
        add_diagnostic(diagnostics, entity.id, entity.type,
            std::string_view(error.what()) == "ifc_mesh_budget_exceeded"
                ? "native_mesh_budget_exceeded" : "native_roof_or_room_geometry_not_representable");
    }
}

void export_fill(const DocumentSnapshot& document, const Entity& entity, int void_id,
    ExportContext& context, std::vector<IfcProjectDiagnostic>& diagnostics) {
    if (!entity.properties.contains("opening_assembly")) return;
    const auto host = resolve_vertical_placement(document,
        document.entities().at(entity.properties.at("wall_id").get<std::string>()));
    require(!context.inactive_design_ids.contains(host.id));
    const auto wall = native_wall(host, context.hosted_openings[host.id]);
    const auto opening = native_opening(entity);
    const auto profile = parse_opening_assembly(entity.properties.at("opening_assembly"));
    const auto operation = native_operation(entity);
    require(entity.properties.value("opening_kind", std::string{}) == opening_assembly_kind_name(profile.kind));
    require(profile.kind == OpeningAssemblyKind::door || !operation);
    auto meshes = ifc_native_fill_mesh(wall, opening, profile, operation,
        context.limits.max_mesh_vertices - context.mesh_vertices,
        context.limits.max_mesh_triangles - context.mesh_triangles);
    const auto frame = fill_frame(wall, opening, operation);
    // The bridge supplies the actual world geometry, including curved frames
    // and swung leaves. Only its coordinate basis changes here.
    for (auto& mesh : meshes)
        for (auto& point : mesh.vertices) {
            const double dx = point[0]-frame.origin.x, dy = point[1]-frame.origin.y;
            point = {dx*frame.x.x + dy*frame.x.y, -dx*frame.x.y + dy*frame.x.x,
                     point[2]-frame.origin.z};
        }
    const auto shape = mesh_shape(meshes, context);
    const auto placement = fill_placement(frame, context);
    const bool door = profile.kind == OpeningAssemblyKind::door;
    const bool passage = profile.kind == OpeningAssemblyKind::passage;
    int fill = 0;
    if (passage) {
        fill = context.builder.add("IFCBUILDINGELEMENTPROXY",
            context.root("fill:" + entity.id, entity.id + " frame", kPassageDescription) + "," +
            step_string(kPassageObjectType, context.limits) + "," + ref(placement) + "," + ref(shape) +
            ",$,.NOTDEFINED.");
    } else {
        fill = context.builder.add(door ? "IFCDOOR" : "IFCWINDOW",
            context.root("fill:" + entity.id, entity.id + " fill") + ",$," + ref(placement) +
            "," + ref(shape) + ",$," + real_text(opening.height) + "," + real_text(fill_overall_width(wall, opening, frame)) +
            (door ? ",.DOOR.," + door_operation_enum(operation) + "," + door_operation_label(operation, context.limits)
                  : ",.WINDOW.," + window_partition_enum(profile) + "," + window_partition_label(profile, context.limits)));
    }
    context.builder.add("IFCRELFILLSELEMENT", context.root("fills:" + entity.id, "") +
        "," + ref(void_id) + "," + ref(fill));
    context.contain(fill);
    auto retained = mesh_metadata(entity, "fill");
    retained.properties["_vertex_ifc_host"] = host.properties;
    retain_properties(retained, fill, context, diagnostics);
}

bool export_curved_native(const DocumentSnapshot& document, const Entity& entity,
    ExportContext& context, std::vector<IfcProjectDiagnostic>& diagnostics) {
    Entity host = entity;
    if (entity.type == "opening") host = resolve_vertical_placement(document,
        document.entities().at(entity.properties.at("wall_id").get<std::string>()));
    require(!context.inactive_design_ids.contains(host.id));
    const auto axis = read_baseline(host);
    if (!axis) return false;
    const auto operation = entity.type == "opening" ? native_operation(entity) : std::nullopt;
    const bool pocket = operation && operation->kind == DoorOperationKind::pocket_sliding;
    const bool corner_host = context.corner_hosts.contains(host.id);
    if (!corner_host && !pocket && std::abs(axis->sweep_radians) <= kTolerance && !host.properties.contains("top_plane") &&
        std::abs(host.properties.contains("slope_rise_m")
            ? host.properties.value("slope_rise_m", 0.0)
            : host.properties.value("slope_rise", 0.0)) <= kTolerance)
        return false;
    // Keep historical gross wall carriers: IfcRelVoidsElement applies the
    // complete mouth/cavity tool. Pocket voids alone need hydrated children.
    const auto wall = pocket ? native_wall(host, context.hosted_openings[host.id]) : native_wall(host);
    const auto gradient = wall_top_gradient(wall);
    if (!corner_host && !pocket && std::abs(axis->sweep_radians) <= kTolerance && gradient.x == 0.0 && gradient.y == 0.0)
        return false;
    const auto meshes = entity.type == "wall"
        ? ifc_native_wall_mesh(wall, context.limits.max_mesh_vertices - context.mesh_vertices,
                              context.limits.max_mesh_triangles - context.mesh_triangles)
        : ifc_native_void_mesh(wall, native_opening(entity),
            context.limits.max_mesh_vertices - context.mesh_vertices,
            context.limits.max_mesh_triangles - context.mesh_triangles);
    const auto shape = mesh_shape(meshes, context);
    const auto product = context.builder.add(entity.type == "wall" ? "IFCWALL" : "IFCOPENINGELEMENT",
        context.root(entity.id, entity.id) + ",$," + ref(context.placement) + "," + ref(shape) +
        (entity.type == "wall" ? ",$,.NOTDEFINED." : ",$,.OPENING."));
    context.product_ids[entity.id] = product;
    auto retained = mesh_metadata(entity, entity.type == "wall" ? "wall" : "void");
    if (corner_host) retained.properties["_vertex_ifc_corner_host"] = host.id;
    if (entity.type == "wall") {
        context.contain(product);
        if (corner_host) {
            auto construction=entity;
            construction.properties["thickness_m"]=wall.thickness;
            construction.properties["height_m"]=wall.height;
            construction.properties["elevation_m"]=wall.elevation;
            export_wall_construction(construction,product,context,diagnostics);
        } else export_wall_construction(entity, product, context, diagnostics);
    } else {
        context.opening_host_links.emplace_back(entity.id, host.id);
        retained.properties["_vertex_ifc_host"] = host.properties;
    }
    retain_properties(retained, product, context, diagnostics);
    if (entity.type == "opening") export_fill(document, entity, product, context, diagnostics);
    return true;
}

Json corner_source_entity(const Entity& entity) {
    auto extensions=entity.extensions;
    const auto prior=extensions.find("ifc_vertex_properties");
    if (prior!=extensions.end() && prior->is_object() && prior->contains("_vertex_ifc_entity")) {
        const auto source=prior->at("_vertex_ifc_entity");
        if (source.is_object() && source.contains("extensions") && source.at("extensions").is_object()) {
            extensions.erase("ifc_vertex_properties"); extensions.erase("ifc_source");
            for (const auto& [key,item] : source.at("extensions").items())
                if (!extensions.contains(key)) extensions[key]=item;
        }
    }
    return {{"id",entity.id},{"type",entity.type},{"required",entity.required},
        {"properties",entity.properties},{"extensions",std::move(extensions)}};
}

void retain_corner_original(const Entity& source, Json& properties, const char* key) {
    const auto prior=source.extensions.find("ifc_vertex_properties");
    if (prior==source.extensions.end() || !prior->is_object()) return;
    if (prior->contains(key)) properties[key]=prior->at(key);
    else if (prior->contains("_vertex_ifc_entity")) properties[key]=prior->at("_vertex_ifc_entity");
}

std::array<double,2> corner_pane_size(const IfcNativeMesh& pane, const RigidFrame& frame) {
    double low=std::numeric_limits<double>::infinity(),high=-low,zlow=low,zhigh=high;
    for (const auto& p : pane.vertices) {
        const auto x=(p[0]-frame.origin.x)*frame.x.x+(p[1]-frame.origin.y)*frame.x.y;
        low=std::min(low,x); high=std::max(high,x); zlow=std::min(zlow,p[2]); zhigh=std::max(zhigh,p[2]);
    }
    require(high>low && zhigh>zlow);
    return {zhigh-zlow,high-low};
}

int export_corner_cut(const Entity& child, const Entity& host, const Wall& wall,
    const HostedOpening& cut, ExportContext& context, std::vector<IfcProjectDiagnostic>& diagnostics) {
    require(native_opening(child)==cut);
    const auto shape=mesh_shape(ifc_native_void_mesh(wall,cut,
        context.limits.max_mesh_vertices-context.mesh_vertices,
        context.limits.max_mesh_triangles-context.mesh_triangles),context);
    const auto product=context.builder.add("IFCOPENINGELEMENT",context.root(child.id,child.id)+
        ",$,"+ref(context.placement)+","+ref(shape)+",$,.OPENING.");
    context.product_ids[child.id]=product; context.opening_host_links.emplace_back(child.id,host.id);
    auto retained=mesh_metadata(child,"void");
    retained.properties["_vertex_ifc_corner_cut"]={{"version",1},
        {"owner_id",child.properties.at("corner_window_id")},{"leg",child.properties.at("corner_leg")}};
    retained.properties["_vertex_ifc_entity"]=corner_source_entity(child);
    retain_corner_original(child,retained.properties,"_vertex_ifc_corner_original_cut");
    retained.properties["_vertex_ifc_host"]=host.properties;
    retain_properties(retained,product,context,diagnostics);
    return product;
}

void export_corner_window(const DocumentSnapshot& document, const Entity& entity,
    ExportContext& context, std::vector<IfcProjectDiagnostic>& diagnostics) {
    const auto checkpoint = context.builder.checkpoint();
    const auto ordinal = context.ordinal, vertices = context.mesh_vertices,
        triangles = context.mesh_triangles, metadata_bytes = context.retained_metadata_charge;
    const auto products = context.product_ids;
    const auto contained = context.contained_products;
    const auto links = context.opening_host_links.size(), diagnostic_count = diagnostics.size();
    try {
        const auto value = parse_corner_window(entity);
        std::array<Entity,2> hosts;
        std::array<Wall,2> walls;
        Json roster = Json::array();
        for (std::size_t leg=0; leg<2; ++leg) {
            require(!context.inactive_design_ids.contains(value.wall_ids[leg]) &&
                !context.inactive_design_ids.contains(value.opening_ids[leg]));
            require(context.product_ids.contains(value.wall_ids[leg]));
            hosts[leg] = resolve_vertical_placement(document,document.entities().at(value.wall_ids[leg]));
            const auto& pose = context.site_placements.at(hosts[leg].id).forward;
            const auto& own = context.presentation.forward;
            require(pose.translation_m.x == own.translation_m.x && pose.translation_m.y == own.translation_m.y &&
                pose.translation_m.z == own.translation_m.z && pose.rotation_radians == own.rotation_radians);
            walls[leg] = native_wall(hosts[leg],context.hosted_openings[hosts[leg].id]);
            context.native_work.charge(32 + walls[leg].openings.size()*4 + walls[leg].pocket_recesses.size()*4);
            context.native_work.charge_cross(walls[leg].openings.size());
        }
        const auto cuts = corner_window_cuts(value,walls);
        auto parts = ifc_native_corner_window_mesh(walls,cuts,value.assembly,
            context.limits.max_mesh_vertices-context.mesh_vertices,
            context.limits.max_mesh_triangles-context.mesh_triangles);
        const auto owner = context.builder.add("IFCELEMENTASSEMBLY",context.root(entity.id,entity.id) +
            ",'VertexCornerWindow'," + ref(context.placement) + ",$,$,.FACTORY.,.USERDEFINED.");
        context.product_ids[entity.id] = owner;
        context.contain(owner);
        std::array<int,3> part_ids{};
        std::array<int,2> void_ids{};
        for (std::size_t index=0; index<3; ++index) {
            auto part_mesh=parts[index];
            int placement=context.placement;
            std::array<double,2> pane_size{};
            if (index>0) {
                const auto frame=fill_frame(walls[index-1],cuts[index-1],std::nullopt);
                pane_size=corner_pane_size(part_mesh,frame);
                placement=fill_placement(frame,context);
                for (auto& p : part_mesh.vertices) {
                    const auto dx=p[0]-frame.origin.x,dy=p[1]-frame.origin.y;
                    p={dx*frame.x.x+dy*frame.x.y,-dx*frame.x.y+dy*frame.x.x,p[2]-frame.origin.z};
                }
            }
            const auto shape = mesh_shape({part_mesh},context);
            part_ids[index] = context.builder.add(index == 0 ? "IFCBUILDINGELEMENTPART" : "IFCWINDOW",
                context.root(entity.id+":part:"+std::to_string(index),entity.id+":part:"+std::to_string(index)) +
                ",$," + ref(placement) + "," + ref(shape) +
                (index == 0 ? ",$,.NOTDEFINED." : ",$,"+real_text(pane_size[0])+","+
                    real_text(pane_size[1])+",.WINDOW.,.SINGLE_PANEL.,$"));
            context.aggregate(owner,part_ids[index],entity.id+":part-link:"+std::to_string(index));
            auto retained = mesh_metadata(entity,"corner_part");
            retained.properties = {{"_vertex_ifc_mesh",retained.properties.at("_vertex_ifc_mesh")},
                {"_vertex_ifc_corner_part",{{"version",1},{"owner_id",entity.id},{"index",index}}}};
            retain_properties(retained,part_ids[index],context,diagnostics);
        }
        for (std::size_t leg=0; leg<2; ++leg) {
            const auto& child = document.entities().at(value.opening_ids[leg]);
            require(child.properties.value("corner_window_id",std::string{}) == entity.id &&
                child.properties.at("corner_leg") == leg && native_opening(child) == cuts[leg]);
            const auto existing=context.product_ids.find(child.id);
            void_ids[leg] = existing==context.product_ids.end() ?
                export_corner_cut(child,hosts[leg],walls[leg],cuts[leg],context,diagnostics) : existing->second;
            context.builder.add("IFCRELFILLSELEMENT",context.root(entity.id+":fills:"+std::to_string(leg),"")+
                ","+ref(void_ids[leg])+","+ref(part_ids[leg+1]));
        }
        for (std::size_t leg=0; leg<2; ++leg) {
            Json children = Json::array();
            for (const auto* child : context.hosted_openings.at(hosts[leg].id)) {
                require(context.product_ids.contains(child->id));
                children.push_back({{"product",context.product_ids.at(child->id)},
                    {"entity",corner_source_entity(*child)}});
            }
            Json row{{"host_product",context.product_ids.at(hosts[leg].id)},
                {"host",corner_source_entity(hosts[leg])},
                {"authored_host",corner_source_entity(document.entities().at(hosts[leg].id))},
                {"openings",std::move(children)}};
            const auto& extensions=document.entities().at(hosts[leg].id).extensions;
            if (extensions.contains("ifc_vertex_properties") && extensions.at("ifc_vertex_properties").is_object() &&
                extensions.at("ifc_vertex_properties").contains("_vertex_ifc_entity"))
                row["original_authored_host"]=extensions.at("ifc_vertex_properties").at("_vertex_ifc_entity");
            roster.push_back(std::move(row));
        }
        auto retained = entity;
        retained.properties["_vertex_ifc_entity"] = corner_source_entity(entity);
        retain_corner_original(entity,retained.properties,"_vertex_ifc_corner_original_owner");
        retained.properties["_vertex_ifc_corner_window"] = {{"version",1},{"parts",part_ids},
            {"voids",void_ids},{"hosts",std::move(roster)}};
        retain_properties(retained,owner,context,diagnostics);
        require(diagnostics.size() == diagnostic_count);
        context.builder.bounded_add(checkpoint.bounded);
    } catch (const std::exception&) {
        context.builder.rollback(checkpoint);
        context.ordinal=ordinal; context.mesh_vertices=vertices; context.mesh_triangles=triangles;
        context.retained_metadata_charge=metadata_bytes; context.product_ids=products;
        context.contained_products=contained; context.opening_host_links.resize(links);
        diagnostics.resize(diagnostic_count);
        add_diagnostic(diagnostics,entity.id,entity.type,"native_corner_window_cohort_not_exported");
    }
}

void export_corner_batch(const DocumentSnapshot& document, ExportContext& context,
    std::vector<IfcProjectDiagnostic>& diagnostics) {
    if (context.corner_batch_attempted) return;
    context.corner_batch_attempted=true;
    const auto checkpoint=context.builder.checkpoint();
    const auto ordinal=context.ordinal,vertices=context.mesh_vertices,triangles=context.mesh_triangles,
        metadata_bytes=context.retained_metadata_charge,links=context.opening_host_links.size(),diagnostic_count=diagnostics.size();
    const auto products=context.product_ids;
    const auto contained=context.contained_products;
    const auto* authored=context.authored_entity;
    const auto presentation=context.presentation;
    const auto placement=context.placement,storey=context.storey;
    const auto prepare=[&](const Entity& owner) {
        context.authored_entity=&owner;
        context.presentation=context.site_placements.at(owner.id);
        context.placement=context.rigid_placement(context.presentation.forward);
        const auto& drawing=context.presentation.drawing_context;
        const auto spatial=!drawing.floor_id.empty() ? drawing.floor_id :
            !drawing.building_id.empty() ? drawing.building_id : drawing.property_id;
        if (spatial.empty()) context.default_hierarchy();
        else { require(context.spatial_ids.contains(spatial)); context.storey=context.spatial_ids.at(spatial); }
    };
    try {
        // Publish real cuts first, so opposite ends of a shared host have a
        // complete actual roster independent of owner/source-ID order.
        for (const auto& [id,owner] : document.entities()) {
            if (owner.type!="corner_window" || context.inactive_design_ids.contains(id)) continue;
            prepare(owner); const auto value=parse_corner_window(owner);
            std::array<Entity,2> hosts;
            std::array<Wall,2> walls;
            for (std::size_t leg=0; leg<2; ++leg) {
                require(!context.inactive_design_ids.contains(value.wall_ids[leg]) &&
                    !context.inactive_design_ids.contains(value.opening_ids[leg]) && context.product_ids.contains(value.wall_ids[leg]));
                hosts[leg]=resolve_vertical_placement(document,document.entities().at(value.wall_ids[leg]));
                context.native_work.charge(32+context.hosted_openings[value.wall_ids[leg]].size()*4);
                walls[leg]=native_wall(hosts[leg],context.hosted_openings[value.wall_ids[leg]]);
            }
            const auto cuts=corner_window_cuts(value,walls);
            for (std::size_t leg=0; leg<2; ++leg)
                export_corner_cut(document.entities().at(value.opening_ids[leg]),hosts[leg],walls[leg],cuts[leg],context,diagnostics);
            require(diagnostics.size()==diagnostic_count);
        }
        for (const auto& [id,owner] : document.entities()) {
            if (owner.type!="corner_window" || context.inactive_design_ids.contains(id)) continue;
            prepare(owner); export_corner_window(document,owner,context,diagnostics);
            require(context.product_ids.contains(id) && diagnostics.size()==diagnostic_count);
        }
        context.builder.bounded_add(checkpoint.bounded);
    } catch (const std::exception&) {
        context.builder.rollback(checkpoint); context.ordinal=ordinal; context.mesh_vertices=vertices;
        context.mesh_triangles=triangles; context.retained_metadata_charge=metadata_bytes;
        context.product_ids=products; context.contained_products=contained; context.opening_host_links.resize(links);
        diagnostics.resize(diagnostic_count);
        for (const auto& [id,owner] : document.entities())
            if (owner.type=="corner_window" && !context.inactive_design_ids.contains(id))
                add_diagnostic(diagnostics,id,owner.type,"native_corner_cohort_batch_not_exported");
    }
    context.authored_entity=authored; context.presentation=presentation; context.placement=placement; context.storey=storey;
}
#endif

void export_terrain(const Entity& entity, ExportContext& context,
    std::vector<IfcProjectDiagnostic>& diagnostics) {
    try {
        const auto terrain=TerrainSurface::from_json(entity.properties.at("model"));
        require(terrain.points().size()<=context.limits.max_mesh_vertices-context.mesh_vertices &&
            terrain.triangles().size()<=context.limits.max_mesh_triangles-context.mesh_triangles);
        context.mesh_vertices+=terrain.points().size(); context.mesh_triangles+=terrain.triangles().size();
        std::string points="(",triangles="(";
        for (const auto& p:terrain.points()) {
            if (points.size()>1) points+=',';
            points+="("+real_text(p.x_m)+","+real_text(p.y_m)+","+real_text(p.elevation_m)+")";
        }
        for (const auto& t:terrain.triangles()) {
            if (triangles.size()>1) triangles+=',';
            triangles+="("+std::to_string(t.point_indices[0]+1)+","+std::to_string(t.point_indices[1]+1)+","+
                std::to_string(t.point_indices[2]+1)+")";
        }
        const auto coordinates=context.builder.add("IFCCARTESIANPOINTLIST3D",points+")");
        const auto faces=context.builder.add("IFCTRIANGULATEDFACESET",ref(coordinates)+",$,.F.,"+triangles+"),$");
        const auto repr=context.builder.add("IFCSHAPEREPRESENTATION",ref(context.representation_context)+",'Body','Tessellation',("+ref(faces)+")");
        const auto shape=context.builder.add("IFCPRODUCTDEFINITIONSHAPE","$,$,("+ref(repr)+")");
        const auto product=context.builder.add("IFCGEOGRAPHICELEMENT",context.root(entity.id,entity.id)+",$,"+
            ref(context.placement)+","+ref(shape)+",$,.TERRAIN.");
        context.product_ids[entity.id]=product; context.contain(product);
        auto retained=entity;
        retained.properties["_vertex_ifc_entity"]={{"id",entity.id},{"type",entity.type},{"required",entity.required},
            {"properties",entity.properties},{"extensions",entity.extensions}};
        retain_properties(retained,product,context,diagnostics);
    } catch (const std::exception&) { add_diagnostic(diagnostics,entity.id,entity.type,"terrain_geometry_not_exported"); }
}

#ifdef SKETCH_IFC_NATIVE_GEOMETRY
Json assembly_profile_provenance(const AssemblyExpandedProfile& p) {
    return {{"part_path",p.part_path},{"type_id",p.type_id},{"profile_id",p.profile.id},
        {"transform",encode_assembly_transform(p.transform)},
        {"material_id",p.material_id ? Json(*p.material_id) : Json(nullptr)},
        {"geometric_volume_m3",p.volume_m3}};
}

Json assembly_quantity_provenance(const AssemblyExpansion& expansion) {
    Json result=Json::array();
    for (const auto& [key,value] : expansion.declared_quantities)
        result.push_back({{"name",key.name},{"unit",static_cast<int>(key.unit)},{"value",value}});
    return result;
}

// Export and recovery use the same exact solid factory. In particular mapped
// circular profiles retain their affine geometry through the native kernel.
std::vector<IfcNativeMesh> independent_assembly_profile_mesh(const AssemblyExpandedProfile& expanded,
    std::size_t vertices, std::size_t triangles) {
    const auto& profile=expanded.profile;
    const auto& transform=expanded.transform;
    if (profile.planar_affine) return ifc_native_assembly_profile_mesh(expanded,vertices,triangles);
    const auto boundary=[&](const Boundary& source) {
        Boundary result=source;
        for (auto& s:result) {
            const auto a=transform_assembly_point({s.start.x,s.start.y,0},transform);
            const auto b=transform_assembly_point({s.end.x,s.end.y,0},transform);
            s.start={a.x,a.y}; s.end={b.x,b.y};
            if (transform.mirrored_y) s.sweep_radians=-s.sweep_radians;
        }
        return result;
    };
    Json holes=Json::array();
    for (const auto& hole:profile.holes) holes.push_back(boundary_json(boundary(hole)));
    const auto height_scale=transform.scale*transform.vertical_scale;
    Entity room{"ifc-assembly-profile","room",{{"boundary",boundary_json(boundary(profile.outer))},
        {"holes",holes},{"height_m",profile.height_m*height_scale},
        {"elevation_m",profile.elevation_m*height_scale+transform.translation_m.z}}};
    return ifc_native_room_mesh(room,vertices,triangles);
}
#endif

void export_independent_assembly(const DocumentSnapshot& document, const Entity& entity,
    ExportContext& context, std::vector<IfcProjectDiagnostic>& diagnostics) {
#ifdef SKETCH_IFC_NATIVE_GEOMETRY
    const auto checkpoint = context.builder.checkpoint();
    const auto ordinal = context.ordinal, initial_vertices = context.mesh_vertices,
        initial_triangles = context.mesh_triangles, metadata_bytes = context.retained_metadata_charge;
    const auto products = context.product_ids, materials = context.material_ids;
    const auto contained = context.contained_products;
    const auto diagnostic_count = diagnostics.size();
    try {
        const auto& expansion=context.assembly_expansions.at(entity.id);
        require(!expansion.profiles.empty());
        // The complete expansion admitted this exact source envelope/catalog.
        // Do not revalidate its mapped overrides or entire type graph once per
        // exported profile/material. Index the already-admitted material names.
        const auto catalog_id=entity.properties.at("assembly_catalog_id").get<std::string>();
        const auto& catalog=document.entities().at(catalog_id);
        auto material_names=context.assembly_material_names.find(catalog_id);
        if(material_names==context.assembly_material_names.end()) {
            std::map<std::string,std::string,std::less<>> names;
            for(const auto& material:catalog.properties.at("model").at("materials"))
                names.emplace(material.at("id").get<std::string>(),material.at("name").get<std::string>());
            material_names=context.assembly_material_names.emplace(catalog_id,std::move(names)).first;
        }
        const bool mapped = std::any_of(expansion.profiles.begin(), expansion.profiles.end(),
            [](const auto& p) { return p.profile.planar_affine.has_value(); });
        std::vector<std::vector<IfcNativeMesh>> profile_meshes;
        std::size_t vertices=context.mesh_vertices, triangles=context.mesh_triangles;
        for (const auto& expanded:expansion.profiles) {
            const auto& profile=expanded.profile;
            std::size_t work=profile.outer.size();
            for (const auto& hole:profile.holes) work+=hole.size();
            context.native_work.charge(work);
            // Native admission and final construction each check edges.
            context.native_work.charge_cross(work);
            context.native_work.charge_cross(work);
            auto meshes=independent_assembly_profile_mesh(expanded,
                context.limits.max_mesh_vertices-vertices,context.limits.max_mesh_triangles-triangles);
            for (const auto& mesh:meshes) {
                require(mesh.vertices.size()<=context.limits.max_mesh_vertices-vertices &&
                    mesh.triangles.size()<=context.limits.max_mesh_triangles-triangles);
                vertices+=mesh.vertices.size(); triangles+=mesh.triangles.size();
            }
            profile_meshes.push_back(std::move(meshes));
        }
        const auto root=context.builder.add("IFCELEMENTASSEMBLY",context.root(entity.id,entity.id)+",'Independent profile assembly',"+
            ref(context.placement)+",$,$,.NOTDEFINED.,.USERDEFINED.");
        context.product_ids[entity.id]=root; context.contain(root);
        Json provenance=Json::array();
        for (std::size_t i=0;i<expansion.profiles.size();++i) {
            const auto& p=expansion.profiles[i]; const auto shape=mesh_shape(profile_meshes[i],context);
            const auto child_id=entity.id+":profile:"+std::to_string(i);
            const auto child=context.builder.add("IFCBUILDINGELEMENTPROXY",context.root(child_id,p.profile.id)+",$,"+
                ref(context.placement)+","+ref(shape)+",$,.ELEMENT.");
            context.aggregate(root,child,"assembly-profile:"+child_id);
            if (p.material_id) {
                const auto key=Json::array({catalog_id,*p.material_id}).dump();
                auto material=context.material_ids.find(key);
                if (material==context.material_ids.end()) {
                    const auto found=material_names->second.find(*p.material_id);
                    require(found!=material_names->second.end());
                    material=context.material_ids.emplace(key,context.builder.add("IFCMATERIAL",step_string(found->second,context.limits)+",$,$")).first;
                }
                context.builder.add("IFCRELASSOCIATESMATERIAL",context.root("assembly-material:"+child_id,"")+",("+ref(child)+"),"+ref(material->second));
            }
            auto row=assembly_profile_provenance(p); row["child_product"]=child;
            provenance.push_back(row);
            Entity retained_child{child_id,"ifc_reference",{{"_vertex_ifc_assembly_profile",
                {{"version",1},{"assembly_product",root},{"ordinal",i},{"provenance",row}}}}};
            retain_properties(retained_child,child,context,diagnostics);
        }
        auto retained=mapped ? mesh_metadata(entity,"assembly_instance") : entity;
        retained.properties["_vertex_ifc_assembly_source"]={{"version",2},{"id",entity.id},{"type",entity.type},{"required",entity.required},
            {"properties",entity.properties},{"extensions",entity.extensions},
            {"catalog",{{"id",catalog.id},{"type",catalog.type},{"required",catalog.required},
                {"properties",catalog.properties},{"extensions",catalog.extensions}}},
            {"profiles",provenance},{"declared_quantities",assembly_quantity_provenance(expansion)},
            {"material_volumes_m3",expansion.material_volumes_m3},{"geometric_volume_m3",expansion.volume_m3}};
        // Declared quantities stay in the exact authored instance/catalog. They
        // are never serialized as geometric volume or scaled by site placement.
        retain_properties(retained,root,context,diagnostics);
        if (mapped) add_diagnostic(diagnostics,entity.id,entity.type,"mapped_assembly_profile_exported_as_native_mesh");
    } catch (const std::exception&) {
        // A late material/metadata/budget refusal cannot leave an incomplete
        // assembly or cached IDs referring to rolled-back STEP records.
        context.builder.rollback(checkpoint);
        context.ordinal=ordinal; context.mesh_vertices=initial_vertices; context.mesh_triangles=initial_triangles;
        context.retained_metadata_charge=metadata_bytes;
        context.product_ids=products; context.material_ids=materials; context.contained_products=contained;
        diagnostics.resize(diagnostic_count);
        add_diagnostic(diagnostics,entity.id,entity.type,"independent_assembly_geometry_not_exported");
    }
#else
    (void)document; (void)context;
    add_diagnostic(diagnostics,entity.id,entity.type,"independent_assembly_runtime_unavailable");
#endif
}

void export_product(const DocumentSnapshot& document, const Entity& entity,
                    ExportContext& context, std::vector<IfcProjectDiagnostic>& diagnostics,
                    const PhysicalWallRoomCheck* physical_room = nullptr) {
    const auto& type = entity.type;
    if (type=="terrain_surface") { export_terrain(entity,context,diagnostics); return; }
    if (type=="assembly_instance") { export_independent_assembly(document,entity,context,diagnostics); return; }
    std::string product_type;
    Boundary boundary;
    std::vector<Boundary> physical_holes;
    bool closed = false;
    bool use_solid = false;
    double depth = 0.0;
    double local_elevation = 0.0;

#ifdef SKETCH_IFC_NATIVE_GEOMETRY
    if (type == "wall_join" || type == "roof_join") {
        export_native_join(document, entity, context, diagnostics);
        return;
    }
    if (type == "stair" || type == "railing") {
        export_native_stair_or_railing(document, entity, context, diagnostics);
        return;
    }
    if (type == "roof" || type == "room") {
        export_native_roof_or_room(document, entity, context, diagnostics);
        return;
    }
    if ((type == "wall" || type == "opening") &&
        export_curved_native(document, entity, context, diagnostics)) return;
#endif

#ifndef SKETCH_IFC_NATIVE_GEOMETRY
    if (type == "wall_join" || type == "roof_join") {
        add_diagnostic(diagnostics, entity.id, type, "native_join_runtime_unavailable");
        return;
    }
    if (type == "stair" || type == "railing") {
        add_diagnostic(diagnostics, entity.id, type, "native_stair_or_railing_runtime_unavailable");
        return;
    }
    if (type == "roof" || type == "room") {
        add_diagnostic(diagnostics, entity.id, type, "native_roof_or_room_runtime_unavailable");
        return;
    }
#endif

    if (type == "wall") {
        const auto baseline = read_baseline(entity);
        if (!baseline) {
            add_diagnostic(diagnostics, entity.id, type, "wall_baseline_not_representable");
            return;
        }
        boundary = {*baseline};
        product_type = "IFCWALL";
        local_elevation = entity.properties.value("elevation_m", 0.0);
        if (entity.properties.is_object()) {
            const auto thickness = entity.properties.value("thickness_m", 0.0);
            const auto height = entity.properties.value("height_m", 0.0);
            const auto length = std::hypot(baseline->end.x - baseline->start.x,
                                           baseline->end.y - baseline->start.y);
            if (!std::isfinite(thickness) || !std::isfinite(height) ||
                !(thickness > kTolerance) || !(height > kTolerance) || !(length > kTolerance)) {
                add_diagnostic(diagnostics, entity.id, type, "wall_profile_metadata_missing");
                return;
            }
            const auto gradient = wall_top_gradient(native_wall(entity));
            if (std::abs(baseline->sweep_radians) > kTolerance ||
                gradient.x != 0.0 || gradient.y != 0.0) {
                add_diagnostic(diagnostics, entity.id, type, "wall_body_not_representable");
                return;
            }
            const Vec2 normal{-(baseline->end.y - baseline->start.y) / length * thickness / 2,
                               (baseline->end.x - baseline->start.x) / length * thickness / 2};
            const Vec2 a{baseline->start.x - normal.x, baseline->start.y - normal.y};
            const Vec2 b{baseline->end.x - normal.x, baseline->end.y - normal.y};
            const Vec2 c{baseline->end.x + normal.x, baseline->end.y + normal.y};
            const Vec2 d{baseline->start.x + normal.x, baseline->start.y + normal.y};
            boundary = {{a,b,0}, {b,c,0}, {c,d,0}, {d,a,0}};
            depth = height;
            use_solid = true;
        }
    } else if (type == "slab") {
        if (!entity.properties.is_object() || !entity.properties.contains("boundary")) {
            add_diagnostic(diagnostics, entity.id, type, "slab_boundary_not_representable");
            return;
        }
        const auto decoded = read_boundary(entity);
        if (!decoded) {
            add_diagnostic(diagnostics, entity.id, type, "slab_boundary_not_representable");
            return;
        }
        boundary = *decoded;
        // A mapped slab exports its effective plan image, never the bare
        // unmapped source rings. Line images stay exact; affine images of
        // circular arcs (elliptical in general) are declared as chords.
        // Its authored holes are exported as profile voids.
        const bool mapped = entity.properties.contains("planar_affine");
        if (mapped) {
            try {
                const auto map = decode_slab_planar_affine(entity.properties.at("planar_affine"));
                std::vector<Boundary> source_holes;
                if (entity.properties.contains("holes") && entity.properties.at("holes").is_array())
                    for (const auto& raw : entity.properties.at("holes")) {
                        Entity hole_entity;
                        hole_entity.properties = {{"boundary", raw}};
                        const auto hole = read_boundary(hole_entity);
                        if (!hole) throw std::invalid_argument("mapped slab hole is not representable");
                        source_holes.push_back(*hole);
                    }
                auto paths = slab_plan_display_boundaries(SlabPlanSource{boundary, source_holes, &map}, 0.00025, 8192);
                const auto curved = [](const Boundary& ring) {
                    return std::any_of(ring.begin(), ring.end(), [](const Segment& s) { return s.sweep_radians != 0.0; });
                };
                bool chords = curved(boundary) || std::any_of(source_holes.begin(), source_holes.end(), curved);
                boundary = std::move(paths.front());
                physical_holes.assign(std::make_move_iterator(paths.begin() + 1), std::make_move_iterator(paths.end()));
                if (chords) add_diagnostic(diagnostics, entity.id, type, "slab_mapped_curves_exported_as_chords");
            } catch (const std::exception&) {
                add_diagnostic(diagnostics, entity.id, type, "slab_mapped_geometry_not_representable");
                return;
            }
        }
        product_type = "IFCSLAB";
        local_elevation = entity.properties.value("elevation_m", 0.0);
        const auto thickness = entity.properties.value("thickness_m", 0.0);
        if (std::isfinite(thickness) && thickness > kTolerance) {
            depth = thickness;
            use_solid = true;
        } else {
            add_diagnostic(diagnostics, entity.id, type, "slab_thickness_not_exported");
        }
        if (!mapped && entity.properties.contains("holes") && entity.properties.at("holes").is_array() &&
            !entity.properties.at("holes").empty())
            add_diagnostic(diagnostics, entity.id, type, "slab_holes_not_exported");
    } else if (type == "boundary" || type == "measurement_boundary" || type == "room_boundary") {
        const bool source_bound = type == "room_boundary" && entity.extensions.contains("physical_wall_room");
        if (source_bound && (!physical_room || !physical_room->current)) {
            add_diagnostic(diagnostics, entity.id, type, "physical_room_source_stale_or_runtime_unavailable");
            return;
        }
        const auto decoded = source_bound ? std::optional<Boundary>{physical_room->boundary} : read_boundary(entity);
        if (!decoded) {
            add_diagnostic(diagnostics, entity.id, type, "boundary_not_representable");
            return;
        }
        boundary = *decoded;
        if (source_bound) physical_holes = physical_room->holes;
        product_type = source_bound ? "IFCSPACE" : "IFCBUILDINGELEMENTPROXY";
#ifdef SKETCH_PHYSICAL_ROOMS
        if (source_bound) {
            const auto drawing = organize_project(document.entities()).drawing_context(entity.id);
            require(drawing.has_value());
            local_elevation = validate_retained_physical_wall_room_lineage(entity, *drawing).effective_elevation_m;
        }
#endif
    } else if (type == "opening") {
        if (!entity.properties.is_object()) {
            add_diagnostic(diagnostics, entity.id, type,
                           "opening_properties_not_representable");
            return;
        }
        const auto host_id = entity.properties.value("wall_id", std::string{});
        const auto host = document.entities().find(host_id);
        if (host == document.entities().end() || host->second.type != "wall") {
            add_diagnostic(diagnostics, entity.id, type, "opening_host_missing");
            return;
        }
        const auto resolved_host = resolve_vertical_placement(document, host->second);
        const auto baseline = read_baseline(resolved_host);
        if (!baseline) {
            add_diagnostic(diagnostics, entity.id, type,
                           "opening_host_baseline_not_representable");
            return;
        }
        if (std::abs(baseline->sweep_radians) > kTolerance) {
            add_diagnostic(diagnostics, entity.id, type,
                           "opening_curved_host_not_representable");
            return;
        }
        const auto read_number = [&](const char* key, double fallback) {
            const auto found = entity.properties.find(key);
            if (found == entity.properties.end()) return fallback;
            return found->is_number() ? found->get<double>()
                                     : std::numeric_limits<double>::quiet_NaN();
        };
        const auto offset = read_number("offset_m", std::numeric_limits<double>::quiet_NaN());
        const auto width = read_number("width_m", std::numeric_limits<double>::quiet_NaN());
        const auto sill = read_number("sill_m", std::numeric_limits<double>::quiet_NaN());
        const auto height = read_number("height_m", std::numeric_limits<double>::quiet_NaN());
        double wall_thickness = 0.0;
        for (const auto* key : {"thickness_m", "thickness"}) {
            const auto found = resolved_host.properties.find(key);
            if (found != resolved_host.properties.end() && found->is_number()) {
                wall_thickness = found->get<double>();
                break;
            }
        }
        double wall_height = 0.0;
        double wall_elevation = 0.0;
        for (const auto* key : {"height_m", "height"}) {
            const auto found = resolved_host.properties.find(key);
            if (found != resolved_host.properties.end() && found->is_number()) {
                wall_height = found->get<double>();
                break;
            }
        }
        for (const auto* key : {"elevation_m", "elevation"}) {
            const auto found = resolved_host.properties.find(key);
            if (found != resolved_host.properties.end() && found->is_number()) {
                wall_elevation = found->get<double>();
                break;
            }
        }
        // A void feature must not outlive an unsupported host body: IFC openings
        // require a host relationship, so retain both as native references.
        if (!std::isfinite(wall_height) || wall_height <= kTolerance ||
            std::abs(resolved_host.properties.value("slope_rise_m", 0.0)) > kTolerance ||
            !resolved_host.properties.contains("height_m") ||
            !resolved_host.properties.contains("thickness_m")) {
            add_diagnostic(diagnostics, entity.id, type, "opening_host_body_not_representable");
            return;
        }
        const auto host_gradient = wall_top_gradient(native_wall(resolved_host));
        if (host_gradient.x != 0.0 || host_gradient.y != 0.0) {
            add_diagnostic(diagnostics, entity.id, type, "opening_host_body_not_representable");
            return;
        }
        const auto length = std::hypot(baseline->end.x - baseline->start.x,
                                       baseline->end.y - baseline->start.y);
        if (!std::isfinite(offset) || !std::isfinite(width) || !std::isfinite(sill) ||
            !std::isfinite(height) || !std::isfinite(wall_thickness) ||
            !std::isfinite(length) || !(length > kTolerance) ||
            !(offset >= -kTolerance) || !(width > kTolerance) || !(sill >= -kTolerance) ||
            !(height > kTolerance) || !(wall_thickness > kTolerance) ||
            offset + width > length + kTolerance) {
            add_diagnostic(diagnostics, entity.id, type,
                           "opening_dimensions_not_representable");
            return;
        }
        if (std::isfinite(wall_height) && wall_height > kTolerance &&
            sill + height > wall_height + kTolerance) {
            add_diagnostic(diagnostics, entity.id, type,
                           "opening_exceeds_host_height");
            return;
        }
        const Vec2 tangent{(baseline->end.x - baseline->start.x) / length,
                           (baseline->end.y - baseline->start.y) / length};
        const Vec2 normal{-tangent.y, tangent.x};
        const auto at = [&](double along, double across) {
            return Vec2{baseline->start.x + tangent.x * along + normal.x * across,
                        baseline->start.y + tangent.y * along + normal.y * across};
        };
        const auto half = wall_thickness * 0.5;
        const auto first = at(offset, -half);
        const auto second = at(offset + width, -half);
        const auto third = at(offset + width, half);
        const auto fourth = at(offset, half);
        boundary = {{first, second, 0.0}, {second, third, 0.0},
                    {third, fourth, 0.0}, {fourth, first, 0.0}};
        product_type = "IFCOPENINGELEMENT";
        depth = height;
        use_solid = true;
        local_elevation = wall_elevation + sill;
        context.opening_host_links.emplace_back(entity.id, host_id);
        if (entity.properties.contains("opening_assembly")) {
#ifndef SKETCH_IFC_NATIVE_GEOMETRY
            add_diagnostic(diagnostics, entity.id, type,
                           "opening_assembly_not_exported");
#endif
        }
    } else if (type == "column" && !entity.required) {
        if (!entity.properties.is_object()) {
            add_diagnostic(diagnostics, entity.id, type, "column_geometry_not_representable");
            return;
        }
        const auto form = entity.properties.value("form", std::string{});
        const auto read_vec3_prop = [&](const char* key) -> std::optional<Point3> {
            const auto found = entity.properties.find(key);
            if (found == entity.properties.end() || !found->is_array() || found->size() != 3 ||
                !(*found)[0].is_number() || !(*found)[1].is_number() || !(*found)[2].is_number())
                return std::nullopt;
            const Point3 value{(*found)[0].get<double>(), (*found)[1].get<double>(), (*found)[2].get<double>()};
            return bounded_point(value) ? std::optional<Point3>(value) : std::nullopt;
        };
        const auto base = read_vec3_prop("base_center_m");
        const auto height = positive_property(entity.properties, "height_m");
        const auto rotation = entity.properties.contains("rotation_rad") && entity.properties.at("rotation_rad").is_number()
            ? entity.properties.at("rotation_rad").get<double>() : 0.0;
        if (!base || !height || !std::isfinite(rotation)) {
            add_diagnostic(diagnostics, entity.id, type, "column_geometry_not_representable");
            return;
        }
        if (form == "rectangular_column") {
            const auto width = positive_property(entity.properties, "width_m");
            const auto col_depth = positive_property(entity.properties, "depth_m");
            if (!width || !col_depth) {
                add_diagnostic(diagnostics, entity.id, type, "column_geometry_not_representable");
                return;
            }
            const double cos_r = std::cos(rotation);
            const double sin_r = std::sin(rotation);
            const double hw = *width * 0.5;
            const double hd = *col_depth * 0.5;
            const auto corner = [&](double lx, double ly) {
                return Vec2{base->x + cos_r * lx - sin_r * ly,
                            base->y + sin_r * lx + cos_r * ly};
            };
            const Vec2 a = corner(-hw, -hd);
            const Vec2 b = corner(hw, -hd);
            const Vec2 c = corner(hw, hd);
            const Vec2 d = corner(-hw, hd);
            boundary = {{a, b, 0.0}, {b, c, 0.0}, {c, d, 0.0}, {d, a, 0.0}};
        } else if (form == "circular_column") {
            const auto radius = positive_property(entity.properties, "radius_m");
            if (!radius) {
                add_diagnostic(diagnostics, entity.id, type, "column_geometry_not_representable");
                return;
            }
            constexpr int kCircleSegments = 24;
            constexpr double kTwoPi = 6.283185307179586476925286766559;
            std::vector<Vec2> ring;
            ring.reserve(kCircleSegments);
            for (int index = 0; index < kCircleSegments; ++index) {
                const double angle = rotation + kTwoPi * static_cast<double>(index) / kCircleSegments;
                ring.push_back({base->x + *radius * std::cos(angle),
                                base->y + *radius * std::sin(angle)});
            }
            boundary.reserve(kCircleSegments);
            for (int index = 0; index < kCircleSegments; ++index) {
                boundary.push_back({ring[index], ring[(index + 1) % kCircleSegments], 0.0});
            }
        } else {
            add_diagnostic(diagnostics, entity.id, type, "column_geometry_not_representable");
            return;
        }
        product_type = "IFCCOLUMN";
        depth = *height;
        use_solid = true;
        local_elevation = base->z;
    } else if (type == "beam" && !entity.required) {
        if (!entity.properties.is_object() || entity.properties.value("form", std::string{}) != "straight_beam") {
            add_diagnostic(diagnostics, entity.id, type, "beam_geometry_not_representable");
            return;
        }
        const auto read_vec3_prop = [&](const char* key) -> std::optional<Point3> {
            const auto found = entity.properties.find(key);
            if (found == entity.properties.end() || !found->is_array() || found->size() != 3 ||
                !(*found)[0].is_number() || !(*found)[1].is_number() || !(*found)[2].is_number())
                return std::nullopt;
            const Point3 value{(*found)[0].get<double>(), (*found)[1].get<double>(), (*found)[2].get<double>()};
            return bounded_point(value) ? std::optional<Point3>(value) : std::nullopt;
        };
        const auto start = read_vec3_prop("start_m");
        const auto end = read_vec3_prop("end_m");
        const auto up = read_vec3_prop("up_dir");
        const auto width = positive_property(entity.properties, "width_m");
        const auto beam_depth = positive_property(entity.properties, "depth_m");
        if (!start || !end || !up || !width || !beam_depth ||
            std::abs(start->z - end->z) > kTolerance) {
            add_diagnostic(diagnostics, entity.id, type, "beam_geometry_not_representable");
            return;
        }
        const double length = std::hypot(end->x - start->x, end->y - start->y);
        const double up_norm = std::hypot(up->x, up->y, up->z);
        if (!std::isfinite(length) || length <= kTolerance || up_norm <= kTolerance ||
            std::abs(up->x) > kTolerance * up_norm || std::abs(up->y) > kTolerance * up_norm ||
            up->z <= kTolerance * up_norm) {
            add_diagnostic(diagnostics, entity.id, type, "beam_geometry_not_representable");
            return;
        }
        const Vec2 normal{-(end->y - start->y) / length * (*width * 0.5),
                          (end->x - start->x) / length * (*width * 0.5)};
        const Vec2 a{start->x - normal.x, start->y - normal.y};
        const Vec2 b{end->x - normal.x, end->y - normal.y};
        const Vec2 c{end->x + normal.x, end->y + normal.y};
        const Vec2 d{start->x + normal.x, start->y + normal.y};
        boundary = {{a, b, 0.0}, {b, c, 0.0}, {c, d, 0.0}, {d, a, 0.0}};
        product_type = "IFCBEAM";
        depth = *beam_depth;
        use_solid = true;
        local_elevation = start->z - *beam_depth * 0.5;
    } else if (type == "property" || type == "building" || type == "floor" || type == "layer" ||
               type == "sheet" || type == "view" || type == "sheet_view_model" ||
               type == "reference_asset" || type == "dxf_source") {
        return;
    } else {
        add_diagnostic(diagnostics, entity.id, type, "entity_not_representable");
        return;
    }

    bool linear_closed = false;
    const auto points = linear_points(boundary, linear_closed);
    if (points.empty()) {
        add_diagnostic(diagnostics, entity.id, type, "curved_geometry_not_representable");
        return;
    }
    closed = linear_closed;
    std::vector<std::vector<Vec2>> hole_points;
    for (const auto& hole : physical_holes) {
        bool hole_closed = false;
        auto points = linear_points(hole, hole_closed);
        if (points.empty() || !hole_closed) {
            add_diagnostic(diagnostics, entity.id, type, "physical_room_curved_holes_not_representable");
            return;
        }
        hole_points.push_back(std::move(points));
    }
    const auto make_polyline = [&](const std::vector<Vec2>& points) {
        std::vector<int> ids;
        ids.reserve(points.size());
        for (const auto point : points) {
            const auto id = context.builder.add("IFCCARTESIANPOINT",
                "(" + real_text(point.x) + "," + real_text(point.y) +
                (use_solid && closed ? ")" : ",0.)"));
            ids.push_back(id);
        }
        std::string args = "(";
        for (std::size_t index = 0; index < ids.size(); ++index) {
            if (index) args += ',';
            args += ref(ids[index]);
        }
        args += ')';
        return context.builder.add("IFCPOLYLINE", std::move(args));
    };
    const auto polyline_points = make_polyline(points);

    int shape{};
    if (use_solid && closed) {
        int profile{};
        if (product_type == "IFCSLAB" && !hole_points.empty()) {
            // Mapped slab voids (only mapped slabs populate slab hole points).
            std::string voids;
            for (const auto& points : hole_points) {
                if (!voids.empty()) voids += ',';
                voids += ref(make_polyline(points));
            }
            profile = context.builder.add("IFCARBITRARYPROFILEDEFWITHVOIDS",
                ".AREA.,$," + ref(polyline_points) + ",(" + voids + ")");
        } else profile = context.builder.add("IFCARBITRARYCLOSEDPROFILEDEF",
            ".AREA.,$," + ref(polyline_points));
        const auto solid = context.builder.add("IFCEXTRUDEDAREASOLID",
            ref(profile) + "," + ref(context.axis_placement) + "," + ref(context.z_direction) +
            "," + real_text(depth));
        shape = context.builder.add("IFCSHAPEREPRESENTATION",
            ref(context.representation_context) + ",'Body','SweptSolid',(" + ref(solid) + ")");
    } else {
        std::string footprint_items = ref(polyline_points);
        for (const auto& points : hole_points) footprint_items += ',' + ref(make_polyline(points));
        shape = context.builder.add("IFCSHAPEREPRESENTATION",
            ref(context.representation_context) + ",'Footprint','Curve3D',(" + footprint_items + ")");
    }
    const auto product_shape = context.builder.add("IFCPRODUCTDEFINITIONSHAPE",
        "$,$,(" + ref(shape) + ")");
    const auto name = step_string(entity.id, context.limits);
    std::string classification;
    if (entity.properties.is_object())
        classification = entity.properties.value("classification", entity.type);
    const auto description = step_string(entity.type + ":" + classification,
                                         context.limits);
    const auto global_id = step_string(guid_for(entity.id, ++context.ordinal), context.limits);
    std::string placement = ref(context.placement);
    if (std::abs(local_elevation) > kTolerance) {
        const auto location = context.builder.add("IFCCARTESIANPOINT",
            "(0.,0.," + real_text(local_elevation) + ")");
        const auto axis = context.builder.add("IFCAXIS2PLACEMENT3D",
            ref(location) + ",$,$");
        const auto local = context.builder.add("IFCLOCALPLACEMENT",
            ref(context.placement) + "," + ref(axis));
        placement = ref(local);
    }
    int product_id{};
    if (product_type == "IFCWALL") {
        product_id = context.builder.add(product_type,
            global_id + "," + ref(context.owner_history) + "," + name + "," +
            description + ",$," + placement + "," + ref(product_shape) + ",$,.NOTDEFINED.");
    } else if (product_type == "IFCSLAB") {
        product_id = context.builder.add(product_type,
            global_id + "," + ref(context.owner_history) + "," + name + "," +
            description + ",$," + placement + "," + ref(product_shape) + ",$,.FLOOR.");
    } else if (product_type == "IFCSPACE") {
        product_id = context.builder.add(product_type,
            global_id + "," + ref(context.owner_history) + "," + name + "," +
            description + ",$," + placement + "," + ref(product_shape) + ",$,.ELEMENT.,.INTERNAL.,$");
    } else if (product_type == "IFCOPENINGELEMENT") {
        product_id = context.builder.add(product_type,
            global_id + "," + ref(context.owner_history) + "," + name + "," +
            description + ",$," + placement + "," + ref(product_shape) + ",$,.OPENING.");
    } else {
        product_id = context.builder.add(product_type,
            global_id + "," + ref(context.owner_history) + "," + name + "," +
            description + ",$," + placement + "," + ref(product_shape) + ",$,.NOTDEFINED.");
    }
    if (product_id > 0) context.product_ids[entity.id] = product_id;
    if (product_type == "IFCSPACE") context.aggregate(context.storey, product_id, "storey-space:" + entity.id);
    else if (type != "opening") context.contain(product_id);
    if (type == "wall") export_wall_construction(entity, product_id, context, diagnostics);
    if (type == "wall" || type == "slab" || type == "opening" ||
        type == "column" || type == "beam") {
        retain_properties(entity, product_id, context, diagnostics);
    }
#ifdef SKETCH_IFC_NATIVE_GEOMETRY
    if (type == "opening") export_fill(document, entity, product_id, context, diagnostics);
#endif
}

struct GeometryResult {
    std::optional<Boundary> boundary;
    std::optional<double> depth;
    RigidFrame frame{};
    Vec2 translation{};
    bool has_translation{};
    bool rotated{};
    bool reliable{true};
    double elevation{};
};

RigidFrame compose_frame(const RigidFrame& parent, const RigidFrame& child) {
    return RigidFrame{
        world_point(parent, child.origin),
        {parent.x.x * child.x.x - parent.x.y * child.x.y,
         parent.x.y * child.x.x + parent.x.x * child.x.y}};
}

std::optional<Point3> unit_direction(const ParsedStep& parsed, std::string_view value,
    Point3 fallback, std::size_t& count, const IfcExchangeLimits& limits) {
    if (value == "$") return fallback;
    const auto id = reference(value);
    if (!id) return std::nullopt;
    const auto* record = find_record(parsed, *id);
    if (!record || record->type != "IFCDIRECTION") return std::nullopt;
    const auto fields = split_top_level(record->args, count, limits);
    if (fields.size() != 1) return std::nullopt;
    const auto coordinates = split_top_level(inner_list(fields[0]), count, limits);
    if (coordinates.size() != 3) return std::nullopt;
    const Point3 direction{number<double>(coordinates[0]), number<double>(coordinates[1]), number<double>(coordinates[2])};
    const double norm = std::hypot(direction.x, direction.y, direction.z);
    if (std::abs(norm-1.0) > kTolerance) return std::nullopt;
    return direction;
}

std::optional<RigidFrame> rigid_axis_placement(const ParsedStep& parsed, const StepRecord& axis,
    std::size_t& count, const IfcExchangeLimits& limits) {
    if (axis.type != "IFCAXIS2PLACEMENT3D") return std::nullopt;
    const auto axis_fields = split_top_level(axis.args, count, limits);
    require(axis_fields.size() == 3);
    // IFC4 AxisAndRefDirProvision requires both directions or neither.
    if ((axis_fields[1] == "$") != (axis_fields[2] == "$")) return std::nullopt;
    const auto up = unit_direction(parsed, axis_fields[1], {0,0,1}, count, limits);
    const auto x = unit_direction(parsed, axis_fields[2], {1,0,0}, count, limits);
    if (!up || !x || std::abs(up->x)>kTolerance || std::abs(up->y)>kTolerance ||
        std::abs(up->z-1.0)>kTolerance || std::abs(x->z)>kTolerance) return std::nullopt;
    const auto origin_id = reference(axis_fields[0]);
    require(origin_id.has_value());
    const auto* origin = find_record(parsed, *origin_id);
    require(origin && origin->type == "IFCCARTESIANPOINT");
    const auto origin_fields = split_top_level(origin->args, count, limits);
    require(origin_fields.size() == 1);
    if (split_top_level(inner_list(origin_fields[0]), count, limits).size() != 3) return std::nullopt;
    const double length = std::hypot(x->x, x->y);
    const Vec2 unit_x{x->x/length, x->y/length};
    RigidFrame result{point_record(*origin, count, limits), unit_x};
    if (!bounded_point(result.origin)) return std::nullopt;
    return result;
}

// Native fills accept only this bounded rigid Z-up subset. Parent rotations
// transform the child origin and X direction, rather than adding translations.
std::optional<RigidFrame> rigid_placement(const ParsedStep& parsed, int id,
    std::set<int>& visited, std::size_t& count, const IfcExchangeLimits& limits) {
    require(visited.size() < 128 && visited.insert(id).second);
    const auto* record = find_record(parsed, id);
    require(record != nullptr);
    if (record->type != "IFCLOCALPLACEMENT") return std::nullopt;
    const auto fields = split_top_level(record->args, count, limits);
    require(fields.size() == 2);
    RigidFrame parent;
    if (fields[0] != "$") {
        const auto parent_id = reference(fields[0]);
        require(parent_id.has_value());
        const auto resolved = rigid_placement(parsed, *parent_id, visited, count, limits);
        if (!resolved) return std::nullopt;
        parent = *resolved;
    }
    const auto axis_id = reference(fields[1]);
    require(axis_id.has_value());
    const auto* axis = find_record(parsed, *axis_id);
    if (!axis) return std::nullopt;
    const auto local = rigid_axis_placement(parsed, *axis, count, limits);
    if (!local) return std::nullopt;
    const RigidFrame result = compose_frame(parent, *local);
    if (!bounded_point(result.origin)) return std::nullopt;
    return result;
}

std::optional<RigidFrame> product_frame(const ParsedStep& parsed,
    const std::vector<std::string>& fields, std::size_t& count, const IfcExchangeLimits& limits) {
    require(fields.size() >= 7);
    const auto placement = reference(fields[5]);
    if (!placement) return std::nullopt;
    std::set<int> visited;
    return rigid_placement(parsed, *placement, visited, count, limits);
}

// Only translation-only swept solid placements are mapped. Parent placements are composed
// explicitly; representation contexts must never overwrite a product placement.
Point3 placement_translation(const ParsedStep& parsed, int id, std::set<int>& visited,
                             bool& unsupported, std::size_t& count,
                             const IfcExchangeLimits& limits) {
    require(visited.size() < 128 && visited.insert(id).second);
    const auto* record = find_record(parsed, id);
    require(record != nullptr);
    const auto fields = split_top_level(record->args, count, limits);
    if (record->type == "IFCLOCALPLACEMENT") {
        require(fields.size() == 2);
        Point3 parent;
        if (fields[0] != "$") {
            const auto parent_id = reference(fields[0]);
            require(parent_id.has_value());
            parent = placement_translation(parsed, *parent_id, visited, unsupported, count, limits);
        }
        const auto axis = reference(fields[1]);
        require(axis.has_value());
        const auto local = placement_translation(parsed, *axis, visited, unsupported, count, limits);
        return {parent.x + local.x, parent.y + local.y, parent.z + local.z};
    }
    require(record->type == "IFCAXIS2PLACEMENT3D" && fields.size() == 3);
    if (fields[1] != "$" || fields[2] != "$") unsupported = true;
    const auto location = reference(fields[0]);
    require(location.has_value());
    const auto* point = find_record(parsed, *location);
    require(point != nullptr);
    return point_record(*point, count, limits);
}

std::optional<std::vector<Vec2>> geometry_points(const ParsedStep& parsed, const StepRecord& record,
                                                 std::size_t& argument_count,
                                                 const IfcExchangeLimits& limits) {
    if (record.type != "IFCPOLYLINE" && record.type != "IFCPOLYLOOP") return std::nullopt;
    const auto fields = split_top_level(record.args, argument_count, limits);
    require(fields.size() == 1);
    const auto ids = list_references(fields[0], argument_count, limits);
    std::vector<Vec2> points;
    points.reserve(ids.size());
    for (const auto id : ids) {
        const auto point = find_record(parsed, id);
        require(point && point->type == "IFCCARTESIANPOINT");
        const auto value = point_record(*point, argument_count, limits);
        require(std::abs(value.z) <= kTolerance);
        points.push_back({value.x, value.y});
    }
    return points;
}

std::optional<Boundary> boundary_from_points(std::vector<Vec2> points, bool close) {
    if (points.size() < 2) return std::nullopt;
    const auto repeated = same_point(points.front(), points.back());
    if ((close || repeated) && !repeated) points.push_back(points.front());
    if (points.size() < 2) return std::nullopt;
    Boundary result;
    result.reserve(points.size() - 1);
    for (std::size_t index = 0; index + 1 < points.size(); ++index)
        result.push_back({points[index], points[index + 1], 0.0});
    if (result.empty()) return std::nullopt;
    return result;
}

GeometryResult geometry_for(const ParsedStep& parsed, const StepRecord& product,
                            std::vector<IfcProjectDiagnostic>& diagnostics,
                            std::size_t& argument_count, const IfcExchangeLimits& limits) {
    GeometryResult result;
    std::queue<int> pending;
    std::set<int> visited;
    const auto product_fields = split_top_level(product.args, argument_count, limits);
    require(product_fields.size() >= 7);
    if (product_fields[5] != "$") {
        const auto placement = reference(product_fields[5]);
        require(placement.has_value());
        std::set<int> placements;
        if (const auto frame = rigid_placement(parsed, *placement, placements, argument_count, limits)) {
            result.frame = *frame;
            result.translation = {frame->origin.x, frame->origin.y};
            result.elevation = frame->origin.z;
            result.has_translation = true;
        } else {
            placements.clear();
            const auto value = placement_translation(parsed, *placement, placements, result.rotated,
                                                     argument_count, limits);
            result.frame = RigidFrame{value, {1.0, 0.0}};
            result.translation = {value.x, value.y};
            result.elevation = value.z;
            result.has_translation = true;
            if (!bounded_point(value)) result.reliable = false;
        }
    }
    if (const auto shape = reference(product_fields[6])) pending.push(*shape);
    while (!pending.empty()) {
        const auto id = pending.front();
        pending.pop();
        if (!visited.insert(id).second) continue;
        const auto record = find_record(parsed, id);
        if (!record) continue;
        if (record->type == "IFCPOLYLINE" || record->type == "IFCPOLYLOOP") {
            try {
                if (!result.boundary) {
                    const auto points = geometry_points(parsed, *record, argument_count, limits);
                    if (points) result.boundary = boundary_from_points(
                        *points, record->type == "IFCPOLYLOOP");
                }
            } catch (...) {
                result.reliable = false;
                add_diagnostic(diagnostics, "#" + std::to_string(record->id), record->type,
                              "polyline_not_reconstructable");
            }
        } else if (record->type == "IFCEXTRUDEDAREASOLID") {
            try {
                const auto fields = split_top_level(record->args, argument_count, limits);
                require(fields.size() == 4);
                const auto candidate = number<double>(fields[3]);
                if (result.depth || candidate <= kTolerance) result.reliable = false;
                if (candidate > kTolerance) result.depth = candidate;
                const auto direction_id = reference(fields[2]);
                require(direction_id.has_value());
                const auto* direction = find_record(parsed, *direction_id);
                require(direction && direction->type == "IFCDIRECTION");
                const auto direction_fields = split_top_level(direction->args, argument_count, limits);
                require(direction_fields.size() == 1);
                const auto components = split_top_level(inner_list(direction_fields[0]), argument_count, limits);
                require(components.size() == 3);
                if (std::abs(number<double>(components[0])) > kTolerance ||
                    std::abs(number<double>(components[1])) > kTolerance ||
                    number<double>(components[2]) <= kTolerance) result.reliable = false;
            } catch (...) {
                result.reliable = false;
                add_diagnostic(diagnostics, "#" + std::to_string(record->id), record->type,
                              "extrusion_depth_not_reconstructable");
            }
        } else if (record->type == "IFCAXIS2PLACEMENT3D") {
            try {
                if (!result.rotated) {
                    if (const auto local = rigid_axis_placement(parsed, *record, argument_count, limits)) {
                        const auto composed = compose_frame(result.frame, *local);
                        if (bounded_point(composed.origin)) {
                            result.frame = composed;
                            result.translation = {composed.origin.x, composed.origin.y};
                            result.elevation = composed.origin.z;
                            result.has_translation = true;
                        } else {
                            result.reliable = false;
                            result.rotated = true;
                        }
                    } else {
                        const auto fields = split_top_level(record->args, argument_count, limits);
                        require(fields.size() == 3);
                        const auto location = reference(fields[0]);
                        if (location) {
                            const auto point = find_record(parsed, *location);
                            require(point && point->type == "IFCCARTESIANPOINT");
                            const auto value = point_record(*point, argument_count, limits);
                            const auto composed = compose_frame(result.frame, RigidFrame{value, {1.0, 0.0}});
                            result.frame = composed;
                            result.translation = {composed.origin.x, composed.origin.y};
                            result.elevation = composed.origin.z;
                            result.has_translation = true;
                        }
                        if (fields[1] != "$" || fields[2] != "$") result.rotated = true;
                    }
                } else {
                    const auto fields = split_top_level(record->args, argument_count, limits);
                    require(fields.size() == 3);
                    const auto location = reference(fields[0]);
                    if (location) {
                        const auto point = find_record(parsed, *location);
                        require(point && point->type == "IFCCARTESIANPOINT");
                        const auto value = point_record(*point, argument_count, limits);
                        result.translation.x += value.x;
                        result.translation.y += value.y;
                        result.elevation += value.z;
                        result.has_translation = true;
                    }
                    if (fields[1] != "$" || fields[2] != "$") result.rotated = true;
                }
            } catch (...) {
                result.reliable = false;
                add_diagnostic(diagnostics, "#" + std::to_string(record->id), record->type,
                              "placement_not_reconstructable");
            }
        } else if (record->type == "IFCINDEXEDPOLYCURVE") {
            result.reliable = false;
            add_diagnostic(diagnostics, "#" + std::to_string(record->id), record->type,
                          "indexed_curve_not_reconstructable");
        }
        // Contexts and profile metadata are not geometry or product placement.
        if (record->type == "IFCPRODUCTDEFINITIONSHAPE") {
            const auto fields = split_top_level(record->args, argument_count, limits);
            require(fields.size() == 3);
            const auto items = list_references(fields[2], argument_count, limits);
            if (items.size() != 1) result.reliable = false;
            for (const auto child : items) pending.push(child);
        } else if (record->type == "IFCSHAPEREPRESENTATION") {
            const auto fields = split_top_level(record->args, argument_count, limits);
            require(fields.size() == 4);
            const auto items = list_references(fields[3], argument_count, limits);
            if (items.size() != 1) result.reliable = false;
            for (const auto child : items) pending.push(child);
        } else {
            if (record->type != "IFCPOLYLINE" && record->type != "IFCPOLYLOOP" &&
                record->type != "IFCEXTRUDEDAREASOLID" && record->type != "IFCAXIS2PLACEMENT3D" &&
                record->type != "IFCCARTESIANPOINT" && record->type != "IFCDIRECTION" &&
                record->type != "IFCARBITRARYCLOSEDPROFILEDEF") result.reliable = false;
            for (const auto child : references(record->args)) pending.push(child);
        }
    }
    if (!result.reliable)
        add_diagnostic(diagnostics, "#" + std::to_string(product.id), product.type,
                       "geometry_semantics_not_reconstructed");
    if (result.boundary && result.has_translation) {
        for (auto& segment : *result.boundary) {
            if (!result.rotated) {
                const auto start = world_point(result.frame, {segment.start.x, segment.start.y, 0.0});
                const auto end = world_point(result.frame, {segment.end.x, segment.end.y, 0.0});
                segment.start = {start.x, start.y};
                segment.end = {end.x, end.y};
            } else {
                segment.start.x += result.translation.x;
                segment.start.y += result.translation.y;
                segment.end.x += result.translation.x;
                segment.end.y += result.translation.y;
            }
        }
    }
    return result;
}

bool is_product(std::string_view type) {
    return type == "IFCWALL" || type == "IFCWALLSTANDARDCASE" || type == "IFCSLAB" ||
           type == "IFCROOF" || type == "IFCSPACE" || type == "IFCDOOR" ||
           type == "IFCWINDOW" || type == "IFCOPENINGELEMENT" || type == "IFCSTAIR" ||
           type == "IFCSTAIRFLIGHT" || type == "IFCRAILING" ||
           type == "IFCCOLUMN" || type == "IFCBEAM" ||
           type == "IFCBUILDINGELEMENTPROXY" || type == "IFCBUILDINGELEMENTPART" ||
           type == "IFCELEMENTASSEMBLY" || type == "IFCGEOGRAPHICELEMENT";
}

bool is_structural(std::string_view type) {
    static constexpr std::string_view values[] = {
        "IFCPERSON", "IFCORGANIZATION", "IFCPERSONANDORGANIZATION", "IFCAPPLICATION",
        "IFCOWNERHISTORY", "IFCSIUNIT", "IFCUNITASSIGNMENT", "IFCPROJECT", "IFCSITE",
        "IFCBUILDING", "IFCBUILDINGSTOREY", "IFCGEOMETRICREPRESENTATIONCONTEXT",
        "IFCGEOMETRICREPRESENTATIONSUBCONTEXT", "IFCCARTESIANPOINT", "IFCDIRECTION",
        "IFCAXIS2PLACEMENT3D", "IFCLOCALPLACEMENT", "IFCARBITRARYCLOSEDPROFILEDEF",
        "IFCEXTRUDEDAREASOLID", "IFCSHAPEREPRESENTATION", "IFCPRODUCTDEFINITIONSHAPE",
        "IFCPOLYLINE", "IFCPOLYLOOP", "IFCFACEOUTERBOUND", "IFCFACE", "IFCCLOSEDSHELL",
        "IFCCARTESIANPOINTLIST3D", "IFCTRIANGULATEDFACESET",
        "IFCSOLIDMODEL", "IFCCONVERSIONBASEDUNIT", "IFCMEASUREWITHUNIT", "IFCDIMENSIONALEXPONENTS",
        "IFCGEOMETRICREPRESENTATIONCONTEXT", "IFCGEOMETRICREPRESENTATIONSUBCONTEXT"};
    return std::find(std::begin(values), std::end(values), type) != std::end(values);
}

bool is_relationship(std::string_view type) {
    return type.size() >= 6 && type.substr(0, 6) == "IFCREL";
}

std::string product_string(const StepRecord& record, std::size_t index,
                           std::size_t& argument_count, const IfcExchangeLimits& limits) {
    const auto fields = split_top_level(record.args, argument_count, limits);
    if (index >= fields.size()) return {};
    if (trim(fields[index]) == "$") return {};
    try { return decode_string(fields[index], limits); }
    catch (...) { return {}; }
}

std::map<int, Json> vertex_properties(const ParsedStep& parsed, std::size_t& count,
                                       const IfcExchangeLimits& limits, std::set<int>& retained_records) {
    std::map<int, Json> result;
    std::size_t retained_charge=0;
    for (const auto& relation : parsed.records) {
        if (relation.type != "IFCRELDEFINESBYPROPERTIES") continue;
        const auto fields = split_top_level(relation.args, count, limits);
        require(fields.size() == 6);
        const auto pset_id = reference(fields[5]);
        if (!pset_id) continue;
        const auto* pset = find_record(parsed, *pset_id);
        require(pset != nullptr);
        if (pset->type != "IFCPROPERTYSET") continue;
        const auto pset_fields = split_top_level(pset->args, count, limits);
        require(pset_fields.size() == 5);
        const auto dialect = decode_string(pset_fields[2], limits);
        if (dialect != "Pset_VertexExchange_v1" && dialect != "Pset_VertexExchange_v2") continue;
        const auto targets=list_references(fields[4],count,limits);
        // Version two is our single-owner source carrier, never a replicated
        // arbitrary attachment across a caller-controlled product list.
        require(!targets.empty() && (dialect!="Pset_VertexExchange_v2" || targets.size()==1));
        const auto properties = list_references(pset_fields[4], count, limits);
        const auto property_text = [&](int id, const std::string& expected_name) {
            const auto* property = find_record(parsed,id);
            require(property && property->type == "IFCPROPERTYSINGLEVALUE");
            const auto fields = split_top_level(property->args,count,limits);
            require(fields.size()==4 && decode_string(fields[0],limits)==expected_name);
            const auto value=trim(fields[2]);
            require(value.starts_with("IFCTEXT(") && value.back()==')');
            return decode_string(value.substr(8,value.size()-9),limits);
        };
        std::string payload;
        if (dialect == "Pset_VertexExchange_v1") {
            require(properties.size()==1);
            payload=property_text(properties.front(),"Properties");
        } else {
            require(properties.size()>=2 && properties.size()<=4097);
            const auto manifest=Json::parse(property_text(properties.front(),"MetadataManifest"),
                [&](int depth,Json::parse_event_t,Json&){ require(depth<=32); return true; },false);
            require(manifest.is_object() && manifest.size()==4 && manifest.contains("version") && manifest.at("version")==1 &&
                manifest.contains("chunks") && manifest.at("chunks").is_number_unsigned() &&
                manifest.contains("bytes") && manifest.at("bytes").is_number_unsigned() &&
                manifest.contains("sha256") && manifest.at("sha256").is_string());
            const auto bytes=manifest.at("bytes").get<std::size_t>();
            require(manifest.at("chunks").get<std::size_t>()==properties.size()-1 && bytes<=8*1024*1024 && bytes<=limits.max_bytes);
            payload.reserve(bytes);
            for (std::size_t i=1;i<properties.size();++i) {
                auto chunk=property_text(properties[i],"PropertiesChunk:"+std::to_string(i-1));
                require(chunk.size()<=bytes-payload.size()); payload+=chunk;
            }
            require(payload.size()==bytes && sha256_hex(std::as_bytes(std::span(payload.data(),payload.size())))==manifest.at("sha256").get<std::string>());
        }
        // Bound JSON nesting independently of the STEP byte limits.
        const auto metadata = Json::parse(payload, [&](int depth, Json::parse_event_t, Json&) {
            require(depth >= 0 && static_cast<std::size_t>(depth) <= kMaximumMetadataDepth); return true;
        }, false);
        const auto charge = metadata_charge(metadata);
        require(targets.size()<=(kMaximumRetainedMetadataCharge-retained_charge)/charge);
        retained_charge+=targets.size()*charge;
        for (const auto id : targets) {
            require(find_record(parsed, id) && result.emplace(id, metadata).second);
        }
        retained_records.insert(relation.id);
        retained_records.insert(pset->id);
        for (const auto id : properties) retained_records.insert(id);
    }
    return result;
}

std::optional<Segment> reconstructed_wall_axis(const GeometryResult& geometry, const Json& metadata) {
    if (!geometry.boundary) return std::nullopt;
    // Keep compatibility with the older axis-only exchange subset.
    if (geometry.boundary->size() == 1 && !geometry.depth)
        return geometry.boundary->front();
    const auto thickness = positive_property(metadata, "thickness_m");
    const auto height = positive_property(metadata, "height_m");
    if (!thickness || !height || !geometry.depth || geometry.boundary->size() != 4 ||
        std::abs(*geometry.depth - *height) > kTolerance || !metadata.contains("baseline")) return std::nullopt;
    auto axis = read_segment(metadata.at("baseline"));
    if (!axis || std::abs(axis->sweep_radians) > kTolerance ||
        same_point(axis->start, axis->end)) return std::nullopt;
    // Native payload coordinates are product-local. Apply the rigid placement
    // accepted by the geometry decoder, then check all corners.
    if (!geometry.rotated) {
        const auto start = world_point(geometry.frame, {axis->start.x, axis->start.y, 0.0});
        const auto end = world_point(geometry.frame, {axis->end.x, axis->end.y, 0.0});
        axis->start = {start.x, start.y};
        axis->end = {end.x, end.y};
    } else {
        axis->start.x += geometry.translation.x; axis->end.x += geometry.translation.x;
        axis->start.y += geometry.translation.y; axis->end.y += geometry.translation.y;
    }
    const auto length = std::hypot(axis->end.x - axis->start.x, axis->end.y - axis->start.y);
    const Vec2 n{-(axis->end.y - axis->start.y) / length * *thickness / 2,
                 (axis->end.x - axis->start.x) / length * *thickness / 2};
    const Vec2 corners[] = {{axis->start.x - n.x, axis->start.y - n.y},
                           {axis->end.x - n.x, axis->end.y - n.y},
                           {axis->end.x + n.x, axis->end.y + n.y},
                           {axis->start.x + n.x, axis->start.y + n.y}};
    for (std::size_t i = 0; i < 4; ++i)
        if (!same_point((*geometry.boundary)[i].start, corners[i]) ||
            !same_point((*geometry.boundary)[i].end, corners[(i + 1) % 4])) return std::nullopt;
    return axis;
}

// IFC4 named and derived units use different role enumerations. USERDEFINED
// does not prove a nonlength role, and an unknown role must not hide a second
// length authority. These lists follow IFC4 ADD2 TC1 IfcMeasureResource.
bool nonlength_named_unit_role(std::string_view role) {
    static constexpr std::string_view roles[] = {
        ".ABSORBEDDOSEUNIT.", ".AMOUNTOFSUBSTANCEUNIT.", ".AREAUNIT.", ".DOSEEQUIVALENTUNIT.",
        ".ELECTRICCAPACITANCEUNIT.", ".ELECTRICCHARGEUNIT.", ".ELECTRICCONDUCTANCEUNIT.",
        ".ELECTRICCURRENTUNIT.", ".ELECTRICRESISTANCEUNIT.", ".ELECTRICVOLTAGEUNIT.",
        ".ENERGYUNIT.", ".FORCEUNIT.", ".FREQUENCYUNIT.", ".ILLUMINANCEUNIT.", ".INDUCTANCEUNIT.",
        ".LUMINOUSFLUXUNIT.", ".LUMINOUSINTENSITYUNIT.", ".MAGNETICFLUXDENSITYUNIT.",
        ".MAGNETICFLUXUNIT.", ".MASSUNIT.", ".PLANEANGLEUNIT.", ".POWERUNIT.", ".PRESSUREUNIT.",
        ".RADIOACTIVITYUNIT.", ".SOLIDANGLEUNIT.", ".THERMODYNAMICTEMPERATUREUNIT.",
        ".TIMEUNIT.", ".VOLUMEUNIT."};
    return std::find(std::begin(roles), std::end(roles), role) != std::end(roles);
}

bool nonlength_derived_unit_role(std::string_view role) {
    static constexpr std::string_view roles[] = {
        ".ANGULARVELOCITYUNIT.", ".AREADENSITYUNIT.", ".COMPOUNDPLANEANGLEUNIT.",
        ".DYNAMICVISCOSITYUNIT.", ".HEATFLUXDENSITYUNIT.", ".INTEGERCOUNTRATEUNIT.",
        ".ISOTHERMALMOISTURECAPACITYUNIT.", ".KINEMATICVISCOSITYUNIT.", ".LINEARVELOCITYUNIT.",
        ".MASSDENSITYUNIT.", ".MASSFLOWRATEUNIT.", ".MOISTUREDIFFUSIVITYUNIT.",
        ".MOLECULARWEIGHTUNIT.", ".SPECIFICHEATCAPACITYUNIT.", ".THERMALADMITTANCEUNIT.",
        ".THERMALCONDUCTANCEUNIT.", ".THERMALRESISTANCEUNIT.", ".THERMALTRANSMITTANCEUNIT.",
        ".VAPORPERMEABILITYUNIT.", ".VOLUMETRICFLOWRATEUNIT.", ".ROTATIONALFREQUENCYUNIT.",
        ".TORQUEUNIT.", ".MOMENTOFINERTIAUNIT.", ".LINEARMOMENTUNIT.", ".LINEARFORCEUNIT.",
        ".PLANARFORCEUNIT.", ".MODULUSOFELASTICITYUNIT.", ".SHEARMODULUSUNIT.",
        ".LINEARSTIFFNESSUNIT.", ".ROTATIONALSTIFFNESSUNIT.", ".MODULUSOFSUBGRADEREACTIONUNIT.",
        ".ACCELERATIONUNIT.", ".CURVATUREUNIT.", ".HEATINGVALUEUNIT.", ".IONCONCENTRATIONUNIT.",
        ".LUMINOUSINTENSITYDISTRIBUTIONUNIT.", ".MASSPERLENGTHUNIT.",
        ".MODULUSOFLINEARSUBGRADEREACTIONUNIT.", ".MODULUSOFROTATIONALSUBGRADEREACTIONUNIT.",
        ".PHUNIT.", ".ROTATIONALMASSUNIT.", ".SECTIONAREAINTEGRALUNIT.", ".SECTIONMODULUSUNIT.",
        ".SOUNDPOWERLEVELUNIT.", ".SOUNDPOWERUNIT.", ".SOUNDPRESSURELEVELUNIT.",
        ".SOUNDPRESSUREUNIT.", ".TEMPERATUREGRADIENTUNIT.", ".TEMPERATURERATEOFCHANGEUNIT.",
        ".THERMALEXPANSIONCOEFFICIENTUNIT.", ".WARPINGCONSTANTUNIT.", ".WARPINGMOMENTUNIT."};
    return std::find(std::begin(roles), std::end(roles), role) != std::end(roles);
}

bool valid_si_unit_role(std::string_view role, std::string_view name, std::string_view prefix) {
    static constexpr std::pair<std::string_view, std::string_view> units[] = {
        {".ELECTRICCURRENTUNIT.", ".AMPERE."}, {".RADIOACTIVITYUNIT.", ".BECQUEREL."},
        {".LUMINOUSINTENSITYUNIT.", ".CANDELA."}, {".ELECTRICCHARGEUNIT.", ".COULOMB."},
        {".VOLUMEUNIT.", ".CUBIC_METRE."}, {".THERMODYNAMICTEMPERATUREUNIT.", ".DEGREE_CELSIUS."},
        {".ELECTRICCAPACITANCEUNIT.", ".FARAD."}, {".MASSUNIT.", ".GRAM."},
        {".ABSORBEDDOSEUNIT.", ".GRAY."}, {".INDUCTANCEUNIT.", ".HENRY."},
        {".FREQUENCYUNIT.", ".HERTZ."}, {".ENERGYUNIT.", ".JOULE."},
        {".THERMODYNAMICTEMPERATUREUNIT.", ".KELVIN."}, {".LUMINOUSFLUXUNIT.", ".LUMEN."},
        {".ILLUMINANCEUNIT.", ".LUX."}, {".LENGTHUNIT.", ".METRE."},
        {".AMOUNTOFSUBSTANCEUNIT.", ".MOLE."}, {".FORCEUNIT.", ".NEWTON."},
        {".ELECTRICRESISTANCEUNIT.", ".OHM."}, {".PRESSUREUNIT.", ".PASCAL."},
        {".PLANEANGLEUNIT.", ".RADIAN."}, {".TIMEUNIT.", ".SECOND."},
        {".ELECTRICCONDUCTANCEUNIT.", ".SIEMENS."}, {".DOSEEQUIVALENTUNIT.", ".SIEVERT."},
        {".AREAUNIT.", ".SQUARE_METRE."}, {".SOLIDANGLEUNIT.", ".STERADIAN."},
        {".MAGNETICFLUXDENSITYUNIT.", ".TESLA."}, {".ELECTRICVOLTAGEUNIT.", ".VOLT."},
        {".POWERUNIT.", ".WATT."}, {".MAGNETICFLUXUNIT.", ".WEBER."}};
    static constexpr std::string_view prefixes[] = {
        ".EXA.", ".PETA.", ".TERA.", ".GIGA.", ".MEGA.", ".KILO.", ".HECTO.", ".DECA.",
        ".DECI.", ".CENTI.", ".MILLI.", ".MICRO.", ".NANO.", ".PICO.", ".FEMTO.", ".ATTO."};
    if (prefix != "$" && std::find(std::begin(prefixes), std::end(prefixes), prefix) == std::end(prefixes))
        return false;
    return std::find(std::begin(units), std::end(units), std::pair{role, name}) != std::end(units);
}

// Every reconstruction uses the actual project's UnitsInContext. Orphan
// declarations neither authorize nor override that linked assignment. Other
// recognized unit roles do not require conversion to prove metre length units.
bool metre_units(const ParsedStep& parsed, std::size_t& count, const IfcExchangeLimits& limits) {
    const StepRecord* project = nullptr;
    for (const auto& record : parsed.records) if (record.type == "IFCPROJECT") {
        if (project) return false; // Multiple project owners are outside this subset.
        project = &record;
    }
    if (!project) return false;
    const auto project_fields = split_top_level(project->args, count, limits);
    if (project_fields.size() != 9) return false;
    const auto assignment_id = reference(project_fields[8]);
    if (!assignment_id) return false;
    const auto* assignment = find_record(parsed, *assignment_id);
    if (!assignment || assignment->type != "IFCUNITASSIGNMENT") return false;
    const auto assignment_fields = split_top_level(assignment->args, count, limits);
    if (assignment_fields.size() != 1) return false;
    const auto units = trim(assignment_fields[0]);
    if (units.size() < 2 || units.front() != '(' || units.back() != ')') return false;
    bool found = false;
    for (const auto& value : split_top_level(inner_list(units), count, limits)) {
        const auto unit_id = reference(value);
        if (!unit_id) return false;
        const auto* unit = find_record(parsed, *unit_id);
        if (!unit) return false;
        const auto fields = split_top_level(unit->args, count, limits);
        if (unit->type == "IFCMONETARYUNIT") {
            if (fields.size() != 1 || fields[0] == "$" || fields[0].front() != '\'' ||
                fields[0].back() != '\'') return false;
            (void)decode_string(fields[0], limits);
            continue;
        }
        if (unit->type == "IFCDERIVEDUNIT") {
            if (fields.size() != 3 || !nonlength_derived_unit_role(upper(fields[1])) ||
                fields[0].front() != '(' || fields[0].back() != ')') return false;
            const auto elements = list_references(fields[0], count, limits);
            if (elements.empty()) return false;
            for (const auto id : elements) {
                const auto* element = find_record(parsed, id);
                if (!element || element->type != "IFCDERIVEDUNITELEMENT") return false;
                const auto element_fields = split_top_level(element->args, count, limits);
                if (element_fields.size() != 2 || !reference(element_fields[0])) return false;
                const auto* component = find_record(parsed, *reference(element_fields[0]));
                if (!component || (component->type != "IFCSIUNIT" &&
                    component->type != "IFCCONVERSIONBASEDUNIT" &&
                    component->type != "IFCCONVERSIONBASEDUNITWITHOFFSET" &&
                    component->type != "IFCCONTEXTDEPENDENTUNIT")) return false;
                (void)number<int>(element_fields[1]);
            }
            if (fields[2] != "$") (void)decode_string(fields[2], limits);
            continue;
        }
        const bool si = unit->type == "IFCSIUNIT";
        const bool conversion = unit->type == "IFCCONVERSIONBASEDUNIT";
        const bool offset = unit->type == "IFCCONVERSIONBASEDUNITWITHOFFSET";
        const bool context = unit->type == "IFCCONTEXTDEPENDENTUNIT";
        if ((!si && !conversion && !offset && !context) ||
            fields.size() != (context ? 3U : offset ? 5U : 4U)) return false;
        const auto role = upper(fields[1]);
        if (role != ".LENGTHUNIT." && !nonlength_named_unit_role(role)) return false;
        if (si) {
            if (fields[0] != "*" || !valid_si_unit_role(role, upper(fields[3]), upper(fields[2]))) return false;
        } else {
            const auto dimensions_id = reference(fields[0]);
            const auto* dimensions = dimensions_id ? find_record(parsed, *dimensions_id) : nullptr;
            if (!dimensions || dimensions->type != "IFCDIMENSIONALEXPONENTS") return false;
            const auto exponents = split_top_level(dimensions->args, count, limits);
            if (exponents.size() != 7) return false;
            for (const auto& exponent : exponents) (void)number<int>(exponent);
            if (fields[2] == "$") return false;
            (void)decode_string(fields[2], limits);
            if (conversion || offset) {
                const auto factor_id = reference(fields[3]);
                const auto* factor = factor_id ? find_record(parsed, *factor_id) : nullptr;
                if (!factor || factor->type != "IFCMEASUREWITHUNIT" ||
                    split_top_level(factor->args, count, limits).size() != 2) return false;
            }
            if (offset) (void)number<double>(fields[4]);
        }
        if (role != ".LENGTHUNIT.") continue;
        if (found || !si || fields[2] != "$" || upper(fields[3]) != ".METRE.") return false;
        found = true;
    }
    return found;
}

std::optional<std::vector<IfcNativeMesh>> product_meshes(const ParsedStep& parsed,
    const StepRecord& product, std::size_t& count, const IfcExchangeLimits& limits,
    std::size_t& vertices, std::size_t& triangles, bool corner_frame = false) {
    const auto fields = split_top_level(product.args, count, limits);
    require(fields.size() >= 7);
    const auto shape_id = reference(fields[6]);
    if (!shape_id) return std::nullopt;
    const auto* shape = find_record(parsed, *shape_id);
    if (!shape || shape->type != "IFCPRODUCTDEFINITIONSHAPE") return std::nullopt;
    const auto shape_fields = split_top_level(shape->args, count, limits);
    require(shape_fields.size() == 3);
    const auto representations = list_references(shape_fields[2], count, limits);
    if (representations.size() != 1) return std::nullopt;
    const auto* representation = find_record(parsed, representations.front());
    if (!representation || representation->type != "IFCSHAPEREPRESENTATION") return std::nullopt;
    const auto rep_fields = split_top_level(representation->args, count, limits);
    require(rep_fields.size() == 4);
    if (rep_fields[1] != "'Body'" || rep_fields[2] != "'Tessellation'") return std::nullopt;
    // The native subset requires an identity world context; product placements
    // are resolved separately. Shifted contexts and coordinate operations do
    // not gain trust merely because native metadata is present.
    const auto context_id = reference(rep_fields[0]);
    if (!context_id) return std::nullopt;
    const auto* context = find_record(parsed, *context_id);
    if (!context || context->type != "IFCGEOMETRICREPRESENTATIONCONTEXT") return std::nullopt;
    const auto context_fields = split_top_level(context->args, count, limits);
    if (context_fields.size() != 6 || context_fields[2] != "3" || context_fields[5] != "$") return std::nullopt;
    const auto axis_id = reference(context_fields[4]);
    if (!axis_id) return std::nullopt;
    const auto* axis = find_record(parsed, *axis_id);
    if (!axis || axis->type != "IFCAXIS2PLACEMENT3D") return std::nullopt;
    const auto axis_fields = split_top_level(axis->args, count, limits);
    if (axis_fields.size() != 3 || axis_fields[1] != "$" || axis_fields[2] != "$") return std::nullopt;
    const auto origin_id = reference(axis_fields[0]);
    if (!origin_id) return std::nullopt;
    const auto* origin = find_record(parsed, *origin_id);
    if (!origin || origin->type != "IFCCARTESIANPOINT") return std::nullopt;
    const auto world = point_record(*origin, count, limits);
    if (std::abs(world.x) > kTolerance || std::abs(world.y) > kTolerance || std::abs(world.z) > kTolerance)
        return std::nullopt;
    if (parsed.coordinate_operations) return std::nullopt;
    std::vector<IfcNativeMesh> result;
    for (const auto id : list_references(rep_fields[3], count, limits)) {
        const auto* item = find_record(parsed, id);
        if (!item || item->type != "IFCTRIANGULATEDFACESET") return std::nullopt;
        const auto mesh_fields = split_top_level(item->args, count, limits);
        require(mesh_fields.size() == 5);
        if (mesh_fields[1] != "$" || mesh_fields[2] != ".T." || mesh_fields[4] != "$")
            return std::nullopt;
        const auto points_id = reference(mesh_fields[0]);
        require(points_id.has_value());
        const auto* points = find_record(parsed, *points_id);
        require(points && points->type == "IFCCARTESIANPOINTLIST3D");
        const auto point_fields = split_top_level(points->args, count, limits);
        require(point_fields.size() == 1);
        IfcNativeMesh mesh;
        for (const auto& point : split_top_level(inner_list(point_fields[0]), count, limits)) {
            require(++vertices <= limits.max_mesh_vertices);
            const auto coordinates = split_top_level(inner_list(point), count, limits);
            require(coordinates.size() == 3);
            mesh.vertices.push_back({number<double>(coordinates[0]), number<double>(coordinates[1]),
                                     number<double>(coordinates[2])});
        }
        require(mesh.vertices.size() >= 3);
        for (const auto& triangle : split_top_level(inner_list(mesh_fields[3]), count, limits)) {
            require(++triangles <= limits.max_mesh_triangles);
            const auto indices = split_top_level(inner_list(triangle), count, limits);
            require(indices.size() == 3);
            std::array<std::size_t, 3> values{};
            for (std::size_t i = 0; i < 3; ++i) {
                const auto value = number<std::size_t>(indices[i]);
                require(value > 0 && value <= mesh.vertices.size());
                values[i] = value - 1;
            }
            require(values[0] != values[1] && values[0] != values[2] && values[1] != values[2]);
            mesh.triangles.push_back(values);
        }
        require(!mesh.triangles.empty());
        result.push_back(std::move(mesh));
    }
    if (result.empty()) return std::nullopt;
    const bool passage = passage_product(product.type, fields, limits);
    if (corner_frame || product.type == "IFCDOOR" || product.type == "IFCWINDOW" || passage ||
        product.type == "IFCROOF" || product.type == "IFCSPACE" || product.type == "IFCSTAIR" ||
        product.type == "IFCRAILING") {
        const auto frame = product_frame(parsed, fields, count, limits);
        if (!frame) return std::nullopt;
        for (auto& mesh : result)
            for (auto& point : mesh.vertices) {
                const auto world_vertex = world_point(*frame, {point[0],point[1],point[2]});
                if (!bounded_point(world_vertex)) return std::nullopt;
                point = {world_vertex.x,world_vertex.y,world_vertex.z};
            }
    } else if (fields[5] != "$") {
        // Native wall and void mesh exports still use world coordinates under
        // identity placement. Their admission remains deliberately unchanged.
        const auto placement = reference(fields[5]); require(placement.has_value());
        bool rotated = false; std::set<int> visited;
        const auto translation = placement_translation(parsed, *placement, visited, rotated, count, limits);
        if (rotated || std::abs(translation.x) > kTolerance || std::abs(translation.y) > kTolerance ||
            std::abs(translation.z) > kTolerance) return std::nullopt;
    }
    return result;
}

bool native_mesh_role(const Json& properties, std::string_view role) {
    const auto tag = properties.find("_vertex_ifc_mesh");
    return tag != properties.end() && tag->is_object() && tag->contains("version") &&
        tag->at("version").is_number_integer() &&
        (tag->at("version") == 1 || (role == "roof" && tag->at("version") == 2)) &&
        tag->contains("role") && tag->at("role").is_string() &&
        tag->at("role").get<std::string>() == role && tag->contains("max_deviation_m") &&
        tag->at("max_deviation_m").is_number() && tag->at("max_deviation_m").get<double>() ==
        ifc_native_mesh_deviation_m;
}

#ifdef SKETCH_IFC_NATIVE_GEOMETRY
bool matching_meshes(const std::vector<IfcNativeMesh>& source, const std::vector<IfcNativeMesh>& expected);

struct NativeReconstructionLedger {
    project_import_detail::GeometryBudget geometry;
    std::size_t vertices;
    std::size_t triangles;
    std::size_t attempts{1024};

    [[noreturn]] static void exhausted() {
        throw std::invalid_argument("ifc_native_reconstruction_budget_exceeded");
    }
    void begin_attempt() {
        if (!attempts) exhausted();
        --attempts; // Failed or mismatching carriers never refund work.
    }
    std::size_t reserve(const Entity& candidate, const Entity* host = nullptr) {
        if (candidate.type == "stair" || candidate.type == "railing") {
            const auto work = stair_railing_work(candidate, host);
            geometry.charge(work);
            for (int i=0; i<3; ++i) geometry.charge_cross(work);
            if (work > std::min(vertices, triangles) / 64) exhausted();
            const auto storage = work * 64;
            vertices -= storage; triangles -= storage;
            return storage;
        }
        // Analytical validators charge the shared ledger before topology work.
        // Keep charges already consumed even if later semantic checks fail.
        if (candidate.type == "roof") project_import_detail::validate_roof(candidate, geometry);
        else project_import_detail::validate_room(candidate, geometry);
        const auto available = std::min(vertices, triangles) / 64;
        std::size_t work = 0;
        const auto charge = [&](std::size_t count) {
            if (work > available || count > available - work) exhausted();
            work += count;
        };
        if (candidate.type == "roof") {
            const auto& p = candidate.properties;
            const auto form = p.at("form").get<std::string>();
            charge(form == "sloped_roof_panel" ? 1 : form == "gable_roof" ? 2 : 4);
            if (p.contains("roof_openings")) {
                charge(p.at("roof_openings").size() * 4);
                for (const auto& opening : p.at("roof_openings")) if (opening.contains("skylight")) {
                    charge(20);
                    // Repeated regeneration keeps each charge within the
                    // individual row ceiling and uses the shared total ledger.
                    for (int i = 0; i < 3; ++i) geometry.charge(p.at("roof_openings").size());
                    for (int i = 0; i < 3; ++i) geometry.charge_cross(p.at("roof_openings").size());
                }
            }
        } else {
            const auto charge_boundary = [&](const Json& boundary) {
                charge(boundary.size());
                for (const auto& edge : boundary) {
                    const auto angle = std::abs(edge.at("sweep_radians").get<double>());
                    if (angle <= 1e-7) continue;
                    const auto& a = edge.at("start"); const auto& b = edge.at("end");
                    const auto radius = std::hypot(b[0].get<double>() - a[0].get<double>(),
                        b[1].get<double>() - a[1].get<double>()) / (2 * std::abs(std::sin(angle * .5)));
                    const auto step = 2 * std::acos(std::clamp(1 - ifc_native_mesh_deviation_m * .5 / radius, -1.0, 1.0));
                    const auto needed = std::ceil(angle / step);
                    if (!std::isfinite(needed) || needed < 1 || needed > static_cast<double>(available - work)) exhausted();
                    charge(static_cast<std::size_t>(needed));
                }
            };
            const auto& p = candidate.properties;
            charge_boundary(p.at(p.contains("boundary") ? "boundary" : "segments"));
            if (p.contains("holes")) for (const auto& hole : p.at("holes")) charge_boundary(hole);
        }
        // Reserve a conservative per-edge/station/cut allowance before the
        // kernel, and pass that allowance as its actual tessellation ceiling.
        // Cumulative failed regeneration cannot consume a fresh exchange cap.
        const auto storage = work * 64;
        vertices -= storage; triangles -= storage;
        return storage;
    }
};

struct NativeRoofRelations {
    std::map<int, std::vector<std::pair<int, int>>> void_parents;
    std::map<int, std::vector<int>> roof_voids;
    std::map<int, std::vector<std::pair<int, int>>> void_fills;
    std::map<int, std::size_t> fill_use;
};

bool proved_roof_skylights(const ParsedStep& parsed, const StepRecord& record,
    const Json& metadata, const Entity& candidate, const std::map<int, Json>& all_metadata,
    const std::map<int, std::vector<IfcNativeMesh>>& all_meshes, const NativeRoofRelations& relations,
    std::size_t& count, const IfcExchangeLimits& limits, std::size_t storage, std::set<int>& consumed) {
    const bool skylights = roof_has_skylights(candidate.properties);
    const auto host_voids = relations.roof_voids.find(record.id);
    const auto& tag = metadata.at("_vertex_ifc_mesh");
    // Historical roof body proof cannot authorize manufactured fills injected
    // into its metadata; v2 explicitly requires the complete child proof.
    if (!skylights) return tag.at("version") == 1 && !metadata.contains("_vertex_ifc_roof_openings") &&
        (host_voids == relations.roof_voids.end() || host_voids->second.empty());
    if (tag.at("version") != 2 || !metadata.contains("_vertex_ifc_roof_openings")) return false;
    const auto& manifest = metadata.at("_vertex_ifc_roof_openings");
    if (!manifest.is_array() || manifest.size() > 256) return false;
    if (host_voids == relations.roof_voids.end() || host_voids->second.size() != manifest.size()) return false;
    std::set<int> declared_voids;
    for (const auto& entry : manifest) {
        if (!entry.is_object() || !entry.contains("void_product") || !entry.at("void_product").is_number_integer() ||
            !declared_voids.insert(entry.at("void_product").get<int>()).second) return false;
    }
    for (const auto id : host_voids->second) if (!declared_voids.contains(id)) return false;
    std::size_t index = 0;
    for (const auto& row : candidate.properties.at("roof_openings")) {
        if (!row.contains("skylight")) continue;
        if (index >= manifest.size()) return false;
        const auto& entry = manifest[index++];
        if (!entry.is_object() || entry.size() != 3 || !entry.contains("opening_id") ||
            entry.at("opening_id") != row.at("id") || !entry.contains("void_product") ||
            !entry.at("void_product").is_number_integer() || !entry.contains("fill_product") ||
            !entry.at("fill_product").is_number_integer()) return false;
        const auto void_id = entry.at("void_product").get<int>(), fill_id = entry.at("fill_product").get<int>();
        const auto* void_record = find_record(parsed, void_id);
        const auto* fill_record = find_record(parsed, fill_id);
        if (!void_record || void_record->type != "IFCOPENINGELEMENT" || !fill_record || fill_record->type != "IFCWINDOW" ||
            !relations.void_parents.contains(void_id) || relations.void_parents.at(void_id).size() != 1 ||
            relations.void_parents.at(void_id).front().first != record.id ||
            !relations.void_fills.contains(void_id) || relations.void_fills.at(void_id).size() != 1 ||
            relations.void_fills.at(void_id).front().first != fill_id || !relations.fill_use.contains(fill_id) ||
            relations.fill_use.at(fill_id) != 1 || consumed.contains(void_id) || consumed.contains(fill_id)) return false;
        for (const auto& [id, role] : {std::pair{void_id,"roof_void"}, std::pair{fill_id,"roof_skylight"}}) {
            if (!all_metadata.contains(id) || !all_meshes.contains(id) || !native_mesh_role(all_metadata.at(id), role)) return false;
            const auto& child_metadata = all_metadata.at(id);
            const auto child = child_metadata.find("_vertex_ifc_roof_child");
            if (child == child_metadata.end() || !child->is_object() || child->size() != 3 ||
                !child->contains("version") || !child->at("version").is_number_integer() || child->at("version") != 1 ||
                !child->contains("roof_product") || !child->at("roof_product").is_number_integer() ||
                child->at("roof_product") != record.id || !child->contains("opening") || child->at("opening") != row) return false;
        }
        const auto void_fields = split_top_level(void_record->args, count, limits);
        const auto fill_fields = split_top_level(fill_record->args, count, limits);
        if (void_fields.size() != 9 || void_fields[4] != "$" || void_fields[7] != "$" || void_fields[8] != ".OPENING." ||
            fill_fields.size() != 13 || fill_fields[4] != "$" || fill_fields[7] != "$" || fill_fields[8] != "$" ||
            fill_fields[9] != "$" || fill_fields[10] != ".SKYLIGHT." || fill_fields[11] != ".SINGLE_PANEL." ||
            fill_fields[12] != "$") return false;
        const auto id = row.at("id").get<std::string>();
        // This ceiling includes bounded semantic validation of the full roof
        // and the fixed planar child; it never resets the file-wide ledger.
        const auto child_storage = (candidate.properties.at("roof_openings").size() + 16) * 64;
        if (child_storage > storage ||
            !matching_meshes(all_meshes.at(void_id), ifc_native_roof_void_mesh(candidate, id, child_storage, child_storage)) ||
            !matching_meshes(all_meshes.at(fill_id), ifc_native_roof_skylight_mesh(candidate, id, child_storage, child_storage))) return false;
        consumed.insert(void_id); consumed.insert(fill_id);
        consumed.insert(relations.void_parents.at(void_id).front().second);
        consumed.insert(relations.void_fills.at(void_id).front().second);
    }
    return index == manifest.size();
}

std::optional<Entity> reconstructed_native_stair_or_railing(const ParsedStep& parsed,
    const StepRecord& record, const Json& metadata, const std::vector<IfcNativeMesh>& meshes,
    std::size_t& count, const IfcExchangeLimits& limits, NativeReconstructionLedger& ledger,
    const Entity* host, const Json* host_metadata) {
    const auto type = record.type == "IFCSTAIR" ? "stair" : "railing";
    if (!native_mesh_role(metadata, type)) return std::nullopt;
    const auto source = metadata.find("_vertex_ifc_entity");
    if (source == metadata.end() || !source->is_object() || source->size() != 6 ||
        !source->contains("version") || !source->at("version").is_number_integer() || source->at("version") != 1 ||
        !source->contains("id") || !source->at("id").is_string() ||
        !source->contains("type") || source->at("type") != type ||
        !source->contains("required") || !source->at("required").is_boolean() ||
        !source->contains("properties") || !source->at("properties").is_object() ||
        !source->contains("extensions") || !source->at("extensions").is_object()) return std::nullopt;
    const auto fields = split_top_level(record.args, count, limits);
    if (fields.size() != 9 || fields[4] != "$" || fields[7] != "$" || fields[8] != ".NOTDEFINED.")
        return std::nullopt;
    auto properties = metadata;
    properties.erase("_vertex_ifc_mesh"); properties.erase("_vertex_ifc_entity");
    properties.erase("_vertex_ifc_host");
    auto authored = source->at("properties"), resolved = properties;
    const auto placement = authored.find("vertical_placement");
    if (placement != authored.end() && placement->is_object() && placement->value("mode", std::string{}) == "level") {
        if (!authored.contains("base_position_m") || !resolved.contains("base_position_m") ||
            !authored.at("base_position_m").is_array() || !resolved.at("base_position_m").is_array() ||
            authored.at("base_position_m").size() != 3 || resolved.at("base_position_m").size() != 3)
            return std::nullopt;
        authored.erase("vertical_placement"); resolved.erase("vertical_placement");
        authored["base_position_m"][2] = 0; resolved["base_position_m"][2] = 0;
    }
    if (authored != resolved) return std::nullopt;
    const bool hosted = properties.contains("host");
    if (hosted ? !host || !host_metadata || !metadata.contains("_vertex_ifc_host") ||
        metadata.at("_vertex_ifc_host") != *host_metadata : host || metadata.contains("_vertex_ifc_host"))
        return std::nullopt;
    if (hosted) {
        const auto& original_rail = source->at("properties");
        const auto& original_stair = host_metadata->at("_vertex_ifc_entity").at("properties");
        const auto portable = [](const Json& p, const char* key) {
            if (!p.contains(key) || !p.at(key).is_string()) return false;
            const auto& id = p.at(key).get_ref<const std::string&>();
            return !id.empty() && id.size() <= 128 && std::all_of(id.begin(),id.end(),[](unsigned char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '-' || c == '_' || c == '.' || c == ':';
            });
        };
        for (const auto* key : {"property_id","building_id","floor_id","layer_id"})
            if (!portable(original_rail,key) || !portable(original_stair,key)) return std::nullopt;
        for (const auto* key : {"property_id","building_id","floor_id"})
            if (original_rail.at(key) != original_stair.at(key)) return std::nullopt;
        const bool rail_phase = original_rail.contains("phase_id"), stair_phase = original_stair.contains("phase_id");
        if (rail_phase != stair_phase || (rail_phase && (!portable(original_rail,"phase_id") ||
            !portable(original_stair,"phase_id") || original_rail.at("phase_id") != original_stair.at("phase_id"))))
            return std::nullopt;
        if (original_rail.contains("vertical_placement")) return std::nullopt;
    }
    Entity candidate{source->at("id").get<std::string>(), type, std::move(properties), false, source->at("extensions")};
    detach_native_context(candidate.properties);
    candidate.properties.erase("vertical_placement");
    const auto storage = ledger.reserve(candidate, host);
    // Validate captured authoring as well as resolved physical parameters.
    // Detaching opaque context cannot hide malformed original stair topology,
    // level-connection syntax or rail host fields from the canonical decoder.
    if (candidate.type == "stair") (void)decode_stair_properties(candidate.id, source->at("properties"));
    else (void)decode_railing_properties(candidate.id, source->at("properties"));
    const auto expected = candidate.type == "stair" ? ifc_native_stair_mesh(candidate, storage, storage)
        : ifc_native_railing_mesh(candidate, host, storage, storage);
    if (!matching_meshes(meshes, expected)) return std::nullopt;
    candidate.extensions["ifc_source"] = {{"record_id",record.id},{"record_type",record.type},{"arguments",record.args}};
    candidate.extensions["ifc_vertex_properties"] = metadata;
    const auto detached_document = Document::create(project_import_detail::detached_ifc_validation_entities(
        host ? std::vector<Entity>{*host,candidate} : std::vector<Entity>{candidate}));
    if (!detached_document.snapshot().is_editable()) return std::nullopt;
    return candidate;
}

std::optional<Entity> reconstructed_native_roof_or_room(const ParsedStep& parsed,
    const StepRecord& record, const Json& metadata, const std::vector<IfcNativeMesh>& meshes,
    std::size_t& count, const IfcExchangeLimits& limits, NativeReconstructionLedger& ledger,
    const std::map<int, Json>& all_metadata, const std::map<int, std::vector<IfcNativeMesh>>& all_meshes,
    const NativeRoofRelations& relations, std::set<int>& consumed) {
    const bool roof = record.type == "IFCROOF";
    if (!native_mesh_role(metadata, roof ? "roof" : "room")) return std::nullopt;
    ledger.begin_attempt();
    const auto source = metadata.find("_vertex_ifc_entity");
    if (source == metadata.end() || !source->is_object() || source->size() != 5 ||
        !source->contains("version") || !source->at("version").is_number_integer() || source->at("version") != 1 ||
        !source->contains("type") || source->at("type") != (roof ? "roof" : "room") ||
        !source->contains("required") || !source->at("required").is_boolean() ||
        !source->contains("properties") || !source->at("properties").is_object() ||
        !source->contains("extensions") || !source->at("extensions").is_object()) return std::nullopt;
    const auto fields = split_top_level(record.args, count, limits);
    if (roof ? fields.size() != 9 || fields[8] != roof_enum(metadata)
             : fields.size() != 11 || fields[8] != ".ELEMENT." || fields[9] != ".INTERNAL." || fields[10] != "$")
        return std::nullopt;
    auto properties = metadata;
    properties.erase("_vertex_ifc_mesh");
    properties.erase("_vertex_ifc_entity");
    properties.erase("_vertex_ifc_roof_openings");
    auto authored_properties = source->at("properties");
    auto resolved_properties = properties;
    const auto placement = authored_properties.find("vertical_placement");
    if (placement != authored_properties.end() && placement->is_object() &&
        placement->value("mode",std::string{}) == "level") {
        // Original level-relative Z remains retained source data. Only the
        // already resolved Z may differ; all other authored facts must agree.
        authored_properties.erase("vertical_placement"); resolved_properties.erase("vertical_placement");
        if (roof) {
            for (auto* value : {&authored_properties,&resolved_properties}) {
                if (!value->contains("base_position_m") || !value->at("base_position_m").is_array() ||
                    value->at("base_position_m").size() != 3 || !value->at("base_position_m").at(2).is_number()) return std::nullopt;
                (*value)["base_position_m"][2] = 0;
            }
        } else {
            for (auto* value : {&authored_properties,&resolved_properties}) {
                if (value->contains("elevation_m")) (*value)["elevation_m"] = 0;
                if (value->contains("elevation")) (*value)["elevation"] = 0;
            }
        }
    }
    if (authored_properties != resolved_properties) return std::nullopt;
    Entity candidate{"ifc-" + std::to_string(record.id), roof ? "roof" : "room", properties,
        false, source->at("extensions")};
    // Charge shared analytical and construction work before entering the
    // kernel, including candidates that will fail the exact mesh comparison.
    detach_native_context(candidate.properties);
    const auto storage = ledger.reserve(candidate);
    const auto expected = roof ? ifc_native_roof_mesh(candidate, storage, storage)
                               : ifc_native_room_mesh(candidate, storage, storage);
    if (!matching_meshes(meshes, expected)) return std::nullopt;
    auto admitted_children = consumed;
    if (roof && !proved_roof_skylights(parsed, record, metadata, candidate, all_metadata, all_meshes,
        relations, count, limits, storage, admitted_children)) return std::nullopt;
    // A resolved world-space import has no reconstructed native level graph.
    // Preserve its original placement/context in the source envelope, while
    // avoiding a second application of that level offset in the imported model.
    candidate.extensions["ifc_source"] = {{"record_id",record.id},{"record_type",record.type},{"arguments",record.args}};
    candidate.extensions["ifc_vertex_properties"] = metadata;
    // Retained metadata cannot bypass the ordinary document boundary (for
    // example reserved extensions or unsupported/dangling active references).
    if (!Document::create({candidate}).snapshot().is_editable()) return std::nullopt;
    if (roof) consumed = std::move(admitted_children);
    return candidate;
}

bool matching_meshes(const std::vector<IfcNativeMesh>& source, const std::vector<IfcNativeMesh>& expected) {
    if (source.size() != expected.size()) return false;
    for (std::size_t i = 0; i < source.size(); ++i) {
        if (source[i].vertices.size() != expected[i].vertices.size() ||
            source[i].triangles != expected[i].triangles) return false;
        for (std::size_t j = 0; j < source[i].vertices.size(); ++j)
            for (std::size_t axis = 0; axis < 3; ++axis)
                if (std::abs(source[i].vertices[j][axis] - expected[i].vertices[j][axis]) > kTolerance)
                    return false;
    }
    return true;
}
#endif

bool same_native_host(const Entity& host, const Json& original) {
    for (const auto* key : {"baseline", "thickness_m", "height_m", "elevation_m"}) {
        if (!original.contains(key) || !host.properties.contains(key) ||
            original.at(key) != host.properties.at(key)) return false;
    }
    return true;
}

bool same_native_opening(const Entity& opening, const Json& metadata) {
    for (const auto* key : {"offset_m", "width_m", "sill_m", "height_m"}) {
        if (!metadata.contains(key) || !metadata.at(key).is_number() ||
            !opening.properties.contains(key) || std::abs(metadata.at(key).get<double>() -
                opening.properties.at(key).get<double>()) > kTolerance) return false;
    }
    return true;
}

std::string reconstructed_opening_kind(const Entity& opening) {
    const auto type = opening.properties.value("ifc_type", std::string{});
    const auto kind = type == "IFCDOOR" ? "door" : type == "IFCWINDOW" ? "window" : "opening";
    if (opening.extensions.contains("ifc_vertex_properties")) {
        const auto& metadata = opening.extensions.at("ifc_vertex_properties");
        // Legacy classification does not authorize a manufactured assembly.
        // An assembly's kind activates only after the separate void/fill proof.
        if (!metadata.contains("opening_assembly") &&
            metadata.contains("opening_kind") && metadata.at("opening_kind").is_string() &&
            (metadata.at("opening_kind") == "door" || metadata.at("opening_kind") == "window"))
            return metadata.at("opening_kind").get<std::string>();
    }
    return kind;
}

#ifdef SKETCH_IFC_NATIVE_GEOMETRY
Entity corner_source(const Json& source, std::string_view type) {
    require(source.is_object() && source.at("id").is_string() && source.at("type") == Json(type) &&
        source.at("properties").is_object() && source.at("extensions").is_object() && source.at("required").is_boolean());
    return {source.at("id").get<std::string>(),std::string(type),source.at("properties"),
        source.at("required").get<bool>(),source.at("extensions")};
}

void corner_detach(Entity& entity) {
    detach_native_context(entity.properties);
    entity.properties.erase("vertical_placement");
    entity.properties.erase("level_id");
    entity.properties.erase("presentation_frame");
    for (auto i=entity.properties.begin(); i!=entity.properties.end();) {
        if (i.key().starts_with("_vertex_ifc_")) i=entity.properties.erase(i);
        else ++i;
    }
    entity.required=false;
}

void corner_scalar(Entity& entity, const char* canonical, const char* legacy, double value) {
    entity.properties[canonical]=value;
    if (entity.properties.contains(legacy)) entity.properties[legacy]=value;
}

void corner_cut_scalars(Entity& entity, const HostedOpening& cut) {
    corner_scalar(entity,"offset_m","offset",cut.offset);
    corner_scalar(entity,"width_m","width",cut.width);
    corner_scalar(entity,"sill_m","sill",cut.sill);
    corner_scalar(entity,"height_m","height",cut.height);
}

std::vector<IfcNativeMesh> corner_world_mesh(std::vector<IfcNativeMesh> meshes, const RigidFrame& frame) {
    for (auto& mesh : meshes) for (auto& point : mesh.vertices) {
        const auto p=world_point(frame,{point[0],point[1],point[2]});
        require(bounded_point(p)); point={p.x,p.y,p.z};
    }
    return meshes;
}

void reconstruct_corner_windows(const ParsedStep& parsed, const std::map<int,Json>& metadata,
    const std::map<int,std::vector<IfcNativeMesh>>& meshes, const NativeRoofRelations& relations,
    const std::map<int,std::vector<int>>& parents, NativeReconstructionLedger& ledger,
    std::size_t& count, const IfcExchangeLimits& limits, IfcProjectImportResult& result) {
    for (const auto& record : parsed.records) {
        const auto found=metadata.find(record.id);
        if (found == metadata.end() || !found->second.contains("_vertex_ifc_corner_window")) continue;
        try {
            ledger.begin_attempt();
            require(record.type == "IFCELEMENTASSEMBLY");
            const auto& properties=found->second;
            const auto& manifest=properties.at("_vertex_ifc_corner_window");
            require(manifest.at("version").is_number_integer() && manifest.at("version") == 1 &&
                manifest.at("hosts").is_array() && manifest.at("hosts").size()==2 &&
                manifest.at("parts").is_array() && manifest.at("parts").size()==3 &&
                manifest.at("voids").is_array() && manifest.at("voids").size()==2);
            auto owner=corner_source(properties.at("_vertex_ifc_entity"),"corner_window");
            const auto value=parse_corner_window(owner);
            for (const auto& [key,item] : owner.properties.items()) require(properties.contains(key) && properties.at(key)==item);
            const auto fields=split_top_level(record.args,count,limits);
            require(fields.size()==10 && fields[4]=="'VertexCornerWindow'" && fields[6]=="$" &&
                fields[8]==".FACTORY." && fields[9]==".USERDEFINED." && decode_string(fields[2],limits)==owner.id &&
                !relations.fill_use.contains(record.id));
            const auto frame=product_frame(parsed,fields,count,limits); require(frame.has_value());
            std::array<Entity,2> source_hosts;
            std::array<Wall,2> walls;
            std::array<int,2> host_ids{},void_ids{};
            std::array<int,3> part_ids{};
            std::map<int,Entity> source_openings;
            std::map<int,Entity> replacements;
            std::map<std::string,Entity,std::less<>> local_state;
            std::set<int> consumed{record.id};
            std::set<int> identities{record.id};
            std::size_t work=64;
            for (std::size_t leg=0; leg<2; ++leg) {
                const auto& row=manifest.at("hosts")[leg];
                require(row.at("host_product").is_number_integer());
                host_ids[leg]=row.at("host_product").get<int>();
                require(identities.insert(host_ids[leg]).second);
                source_hosts[leg]=corner_source(row.at("host"),"wall");
                const auto authored_host=corner_source(row.at("authored_host"),"wall");
                require(authored_host.id==source_hosts[leg].id);
                // Raw level/context payload is retained provenance only. The
                // separately labelled resolved descriptor must prove meshes.
                if (row.contains("original_authored_host"))
                    (void)corner_source(row.at("original_authored_host"),"wall");
                require(source_hosts[leg].id==value.wall_ids[leg] && metadata.contains(host_ids[leg]) && meshes.contains(host_ids[leg]));
                const auto* host_record=find_record(parsed,host_ids[leg]); require(host_record && host_record->type=="IFCWALL");
                const auto& host_metadata=metadata.at(host_ids[leg]);
                require(native_mesh_role(host_metadata,"wall") && host_metadata.at("_vertex_ifc_corner_host")==source_hosts[leg].id);
                for (const auto& [key,item] : source_hosts[leg].properties.items())
                    require(host_metadata.contains(key) && host_metadata.at(key)==item);
                const auto host_fields=split_top_level(host_record->args,count,limits);
                const auto host_frame=product_frame(parsed,host_fields,count,limits);
                require(host_frame && same_frame(*host_frame,*frame) && decode_string(host_fields[2],limits)==source_hosts[leg].id);
                require(row.at("openings").is_array() && row.at("openings").size()<=128);
                std::vector<const Entity*> roster;
                std::set<int> roster_ids;
                for (const auto& entry : row.at("openings")) {
                    require(entry.at("product").is_number_integer());
                    const auto id=entry.at("product").get<int>();
                    require(roster_ids.insert(id).second && identities.insert(id).second);
                    const auto* cut_record=find_record(parsed,id);
                    require(cut_record && cut_record->type=="IFCOPENINGELEMENT" && metadata.contains(id) && meshes.contains(id));
                    auto cut=corner_source(entry.at("entity"),"opening");
                    const auto cut_fields=split_top_level(cut_record->args,count,limits);
                    require(cut_fields.size()==9 && cut_fields[8]==".OPENING." &&
                        cut.properties.at("wall_id")==source_hosts[leg].id && decode_string(cut_fields[2],limits)==cut.id);
                    for (const auto& [key,item] : cut.properties.items()) require(metadata.at(id).contains(key) && metadata.at(id).at(key)==item);
                    require(native_mesh_role(metadata.at(id),"void") && relations.void_parents.contains(id) &&
                        relations.void_parents.at(id).size()==1 && relations.void_parents.at(id)[0].first==host_ids[leg]);
                    const auto cut_frame=product_frame(parsed,cut_fields,count,limits);
                    require(cut_frame && same_frame(*cut_frame,*frame));
                    auto [inserted,unique]=source_openings.emplace(id,std::move(cut)); require(unique);
                    roster.push_back(&inserted->second);
                    consumed.insert(relations.void_parents.at(id)[0].second);
                }
                require(relations.roof_voids.contains(host_ids[leg]) && relations.roof_voids.at(host_ids[leg]).size()==roster_ids.size());
                for (const auto id : relations.roof_voids.at(host_ids[leg])) require(roster_ids.contains(id));
                walls[leg]=native_wall(source_hosts[leg],roster);
                work += 32+walls[leg].openings.size()*4+walls[leg].pocket_recesses.size()*4;
                ledger.geometry.charge_cross(walls[leg].openings.size());
                auto detached=source_hosts[leg]; corner_detach(detached); local_state.emplace(detached.id,std::move(detached));
            }
            ledger.geometry.charge(work);
            if (work > std::min(ledger.vertices,ledger.triangles)/256) NativeReconstructionLedger::exhausted();
            const auto storage=work*256; ledger.vertices-=storage; ledger.triangles-=storage;
            for (const auto& [id,source] : source_openings) {
                const auto leg=source.properties.at("wall_id")==source_hosts[0].id ? 0 : 1;
                require(matching_meshes(meshes.at(id),corner_world_mesh(ifc_native_void_mesh(walls[leg],native_opening(source),storage,storage),*frame)));
                if (!source.properties.contains("corner_window_id") || source.properties.at("corner_window_id")==owner.id) {
                    auto detached=source; corner_detach(detached); local_state.emplace(detached.id,std::move(detached));
                }
            }
            auto local_owner=owner; corner_detach(local_owner); local_state.emplace(owner.id,std::move(local_owner));
            validate_corner_window_state(local_state);
            const auto cuts=corner_window_cuts(value,walls);
            const auto expected_parts=ifc_native_corner_window_mesh(walls,cuts,value.assembly,storage,storage);
            for (std::size_t leg=0; leg<2; ++leg) {
                require(manifest.at("voids")[leg].is_number_integer());
                void_ids[leg]=manifest.at("voids")[leg].get<int>();
                require(source_openings.contains(void_ids[leg]) && source_openings.at(void_ids[leg]).id==value.opening_ids[leg]);
                const auto& tag=metadata.at(void_ids[leg]).at("_vertex_ifc_corner_cut");
                require(tag.at("version").is_number_integer() && tag.at("version")==1 &&
                    tag.at("owner_id")==owner.id && tag.at("leg").is_number_integer() && tag.at("leg")==leg &&
                    metadata.at(void_ids[leg]).at("_vertex_ifc_entity")==corner_source_entity(source_openings.at(void_ids[leg])));
            }
            for (std::size_t index=0; index<3; ++index) {
                require(manifest.at("parts")[index].is_number_integer());
                part_ids[index]=manifest.at("parts")[index].get<int>(); require(identities.insert(part_ids[index]).second);
                const auto* part=find_record(parsed,part_ids[index]);
                require(part && part->type==(index==0 ? "IFCBUILDINGELEMENTPART" : "IFCWINDOW") &&
                    parents.contains(part->id) && parents.at(part->id)==std::vector<int>{record.id} && metadata.contains(part->id) && meshes.contains(part->id));
                const auto& tag=metadata.at(part->id).at("_vertex_ifc_corner_part");
                require(native_mesh_role(metadata.at(part->id),"corner_part") && tag.at("version").is_number_integer() &&
                    tag.at("version")==1 && tag.at("owner_id")==owner.id && tag.at("index").is_number_integer() && tag.at("index")==index);
                const auto pf=split_top_level(part->args,count,limits);
                const auto part_frame=product_frame(parsed,pf,count,limits); require(part_frame.has_value());
                if (index>0) {
                    const auto local=fill_frame(walls[index-1],cuts[index-1],std::nullopt);
                    const RigidFrame placed{world_point(*frame,local.origin),
                        {frame->x.x*local.x.x-frame->x.y*local.x.y,frame->x.y*local.x.x+frame->x.x*local.x.y}};
                    require(same_frame(*part_frame,placed));
                    const auto pane_size=corner_pane_size(expected_parts[index],local);
                    require(pf.size()==13 && pf[10]==".WINDOW." && pf[11]==".SINGLE_PANEL." && pf[12]=="$" &&
                        std::abs(number<double>(pf[8])-pane_size[0])<=kTolerance && std::abs(number<double>(pf[9])-pane_size[1])<=kTolerance);
                    const auto fill=relations.void_fills.find(void_ids[index-1]);
                    require(fill!=relations.void_fills.end() && fill->second.size()==1 && fill->second[0].first==part->id && relations.fill_use.at(part->id)==1);
                    consumed.insert(fill->second[0].second);
                } else require(same_frame(*part_frame,*frame) && !relations.fill_use.contains(part->id) &&
                    pf.size()==9 && pf[8]==".NOTDEFINED.");
                require(matching_meshes(meshes.at(part->id),corner_world_mesh({expected_parts[index]},*frame)));
                consumed.insert(part->id);
            }
            for (const auto& [child,ps] : parents) if (std::find(ps.begin(),ps.end(),record.id)!=ps.end())
                require(std::find(part_ids.begin(),part_ids.end(),child)!=part_ids.end());
            for (const auto& relation : parsed.records) {
                if (relation.type=="IFCRELAGGREGATES") {
                    const auto f=split_top_level(relation.args,count,limits);
                    require(f.size()==6);
                    if (reference(f[4])==record.id) consumed.insert(relation.id);
                } else if (relation.type=="IFCRELCONTAINEDINSPATIALSTRUCTURE") {
                    const auto f=split_top_level(relation.args,count,limits);
                    require(f.size()==6);
                    const auto target=reference(f[5]); require(target && find_record(parsed,*target));
                    for (const auto child : list_references(f[4],count,limits)) {
                        require(find_record(parsed,child));
                        require(std::find(part_ids.begin(),part_ids.end(),child)==part_ids.end());
                    }
                }
            }
            std::set<int> detached_materials;
            const auto provenance=[&](Entity candidate,int id) {
                const auto* source=find_record(parsed,id); require(source);
                corner_detach(candidate); candidate.id="ifc-"+std::to_string(id);
                candidate.extensions["ifc_source"]={{"record_id",id},{"record_type",source->type},{"arguments",source->args}};
                candidate.extensions["ifc_vertex_properties"]=metadata.at(id);
                if (candidate.properties.erase("material_assignment")) detached_materials.insert(id);
                if (candidate.type=="wall" && candidate.properties.contains("layers"))
                    for (auto& layer : candidate.properties.at("layers"))
                        if (layer.erase("material_assignment")) detached_materials.insert(id);
                return candidate;
            };
            for (std::size_t leg=0; leg<2; ++leg) {
                require(matching_meshes(meshes.at(host_ids[leg]),corner_world_mesh(ifc_native_wall_mesh(native_wall(source_hosts[leg]),storage,storage),*frame)));
                auto host=provenance(source_hosts[leg],host_ids[leg]);
                const auto& row=manifest.at("hosts")[leg];
                host.extensions["ifc_vertex_properties"]["_vertex_ifc_entity"]=
                    row.contains("original_authored_host") ? row.at("original_authored_host") : row.at("authored_host");
                host.extensions["ifc_vertex_properties"]["_vertex_ifc_corner_authored_host"]=row.at("authored_host");
                const auto& baseline=walls[leg].baseline;
                const auto a=world_point(*frame,{baseline.start.x,baseline.start.y,walls[leg].elevation});
                const auto b=world_point(*frame,{baseline.end.x,baseline.end.y,walls[leg].elevation});
                host.properties["baseline"]=boundary_json(Boundary{{{a.x,a.y},{b.x,b.y},0.0}})[0];
                corner_scalar(host,"thickness_m","thickness",walls[leg].thickness);
                corner_scalar(host,"height_m","height",walls[leg].height);
                corner_scalar(host,"elevation_m","elevation",a.z);
                host.properties["ifc_name"]=source_hosts[leg].id;
                if (walls[leg].top_gradient_m_per_m) {
                    const auto g=*walls[leg].top_gradient_m_per_m;
                    host.properties["top_plane"]=wall_top_plane_json(
                        {g.x*frame->x.x-g.y*frame->x.y,g.x*frame->x.y+g.y*frame->x.x});
                }
                replacements.emplace(host_ids[leg],std::move(host));
            }
            std::set<int> unproved_assemblies;
            for (const auto& [id,source] : source_openings) {
                // Adjacent ordinary voids are part of the proved host roster.
                // Their separate manufacturing assemblies still use the
                // existing independent fill proof and retained-source route.
                if (source.properties.contains("corner_window_id")) continue;
                auto cut=provenance(source,id);
                corner_cut_scalars(cut,native_opening(source));
                const auto leg=source.properties.at("wall_id")==source_hosts[0].id ? 0 : 1;
                cut.properties["wall_id"]="ifc-"+std::to_string(host_ids[leg]);
                const auto existing=std::find_if(result.entities.begin(),result.entities.end(),[&](const auto& e) {
                    return e.id==cut.id && e.type=="opening" && e.properties.contains("opening_assembly");
                });
                if (existing!=result.entities.end()) {
                    cut.properties["opening_assembly"]=existing->properties.at("opening_assembly");
                    if (existing->properties.contains("door_operation")) cut.properties["door_operation"]=existing->properties.at("door_operation");
                } else if (cut.properties.erase("opening_assembly")) {
                    const auto operation=native_operation(source);
                    // Compound pocket voids require their proved operating
                    // assembly. They cannot become mouth-only active cuts.
                    require(!operation || operation->kind!=DoorOperationKind::pocket_sliding);
                    cut.properties.erase("door_operation"); unproved_assemblies.insert(id);
                }
                replacements.emplace(id,std::move(cut)); consumed.insert(id);
            }
            for (std::size_t leg=0; leg<2; ++leg) {
                auto cut=provenance(source_openings.at(void_ids[leg]),void_ids[leg]);
                corner_cut_scalars(cut,cuts[leg]);
                cut.properties["wall_id"]="ifc-"+std::to_string(host_ids[leg]);
                cut.properties["corner_window_id"]="ifc-"+std::to_string(record.id);
                replacements.emplace(void_ids[leg],std::move(cut)); consumed.insert(void_ids[leg]);
            }
            owner=provenance(std::move(owner),record.id);
            for (std::size_t leg=0; leg<2; ++leg) {
                owner.properties["wall_ids"][leg]="ifc-"+std::to_string(host_ids[leg]);
                owner.properties["opening_ids"][leg]="ifc-"+std::to_string(void_ids[leg]);
            }
            replacements.emplace(record.id,std::move(owner));
            // All proof and allocation completes before publishing any cohort member.
            auto entities=result.entities;
            for (auto& candidate : entities) {
                const auto id=candidate.extensions.at("ifc_source").at("record_id").get<int>();
                if (replacements.contains(id)) candidate=replacements.at(id);
            }
            std::erase_if(entities,[&](const Entity& candidate) {
                const auto id=candidate.extensions.at("ifc_source").at("record_id").get<int>();
                return consumed.contains(id) && !replacements.contains(id);
            });
            const auto detached=project_import_detail::detached_ifc_validation_entities(entities);
            std::map<std::string,Entity,std::less<>> graph;
            for (const auto& candidate : detached)
                require(graph.emplace(candidate.id,candidate).second);
            validate_corner_window_state(graph);
            require(Document::create(detached).snapshot().is_editable());
            result.entities=std::move(entities);
            std::erase_if(result.diagnostics,[&](const auto& diagnostic) {
                return std::any_of(consumed.begin(),consumed.end(),[&](int id){return diagnostic.source_id=="#"+std::to_string(id);});
            });
            for (const auto id : unproved_assemblies) add_diagnostic(result.diagnostics,"#"+std::to_string(id),
                "IFCOPENINGELEMENT","adjacent_opening_assembly_retained_not_reconstructed");
            for (const auto id : detached_materials) add_diagnostic(result.diagnostics,"#"+std::to_string(id),
                find_record(parsed,id)->type,"native_corner_material_references_retained_not_reconstructed");
            add_diagnostic(result.diagnostics,"#"+std::to_string(record.id),record.type,"native_corner_context_retained_not_reconstructed");
        } catch (const std::exception& error) {
            add_diagnostic(result.diagnostics,"#"+std::to_string(record.id),record.type,
                std::string_view(error.what())=="ifc_native_reconstruction_budget_exceeded" || std::string_view(error.what())=="ifc_mesh_budget_exceeded" ?
                    "native_corner_reconstruction_budget_exceeded" : "native_corner_geometry_metadata_inconsistent");
        }
    }
}

void reconstruct_independent_assemblies(const ParsedStep& parsed, const std::map<int,Json>& metadata,
    const std::map<int,std::vector<IfcNativeMesh>>& meshes, const NativeRoofRelations& relations,
    const std::map<int,std::vector<int>>& parents, NativeReconstructionLedger& ledger,
    std::size_t& count, const IfcExchangeLimits& limits, IfcProjectImportResult& result) {
    if (std::none_of(metadata.begin(),metadata.end(),[](const auto& entry) {
        return entry.second.contains("_vertex_ifc_assembly_source");
    })) return;
    std::map<int,std::vector<int>> materials, contained;
    std::map<std::string,std::size_t> product_guids, source_ids;
    std::set<int> project_contexts;
    for (const auto& record : parsed.records) {
        if (record.type=="IFCPROJECT") {
            const auto fields=split_top_level(record.args,count,limits);
            if (fields.size()==9 && fields[7]!="$")
                for (const auto id : list_references(fields[7],count,limits)) project_contexts.insert(id);
        }
        if (is_product(record.type)) {
            const auto fields=split_top_level(record.args,count,limits);
            require(!fields.empty()); ++product_guids[decode_string(fields[0],limits)];
        }
        if (record.type=="IFCRELASSOCIATESMATERIAL" || record.type=="IFCRELCONTAINEDINSPATIALSTRUCTURE") {
            const auto fields=split_top_level(record.args,count,limits);
            require(fields.size()==6);
            const auto owner=reference(fields[5]); require(owner.has_value());
            for (const auto child : list_references(fields[4],count,limits))
                (record.type=="IFCRELASSOCIATESMATERIAL" ? materials : contained)[child].push_back(*owner);
        }
    }
    for (const auto& [id,p] : metadata) {
        (void)id;
        const auto tag=p.find("_vertex_ifc_assembly_source");
        if (tag!=p.end() && tag->is_object() && tag->contains("id") && tag->at("id").is_string())
            ++source_ids[tag->at("id").get<std::string>()];
    }
    AssemblyCatalogTransferBudget catalog_budget;
    AssemblyExpansionBudget expansion_budget;
    // All failed catalog/override attempts consume these exchange-wide ledgers.
    const auto charge_profiles=[&](const Json& profiles, bool reserve_mapped=false) {
        require(profiles.is_array() && profiles.size()<=4096);
        for (const auto& p : profiles) {
            require(p.is_object() && p.at("outer").is_array() && p.at("holes").is_array());
            auto work=p.at("outer").size();
            for (const auto& hole : p.at("holes")) { require(hole.is_array()); work+=hole.size(); }
            for (int pass=0; pass<3; ++pass) ledger.geometry.charge(work);
            if (reserve_mapped && p.contains("planar_affine")) {
                // Match the canonical raw mapped-profile reservation, including
                // nonlinear arc work, before a transactional decoder can fail.
                // Complete-catalog preflight already covers catalog profiles.
                std::size_t arcs=0;
                const auto ring=[&](const Json& edges) {
                    for (const auto& edge : edges) if (edge.at("sweep_radians")!=0) ++arcs;
                };
                ring(p.at("outer")); for (const auto& hole : p.at("holes")) ring(hole);
                const auto product=[&](std::initializer_list<std::size_t> factors) {
                    const auto remaining=catalog_budget.max_validation_work-catalog_budget.consumed_validation_work;
                    if (std::find(factors.begin(),factors.end(),0)!=factors.end()) return;
                    std::size_t charge=1;
                    for (const auto factor : factors) {
                        if (factor>remaining/charge) NativeReconstructionLedger::exhausted();
                        charge*=factor;
                    }
                    catalog_budget.consumed_validation_work+=charge;
                };
                const auto topology=work+p.at("holes").size()+1;
                product({24,topology,topology}); product({900000,arcs,work});
            }
        }
    };
    const auto charge_overrides=[&](const Json& instance, bool reserve_mapped=false) {
        require(instance.is_object());
        if (instance.contains("profile_overrides")) charge_profiles(instance.at("profile_overrides"),reserve_mapped);
        if (instance.contains("nested_overrides")) {
            const auto& rows=instance.at("nested_overrides"); require(rows.is_array() && rows.size()<=4096);
            for (const auto& row : rows)
                if (row.contains("profile_overrides")) charge_profiles(row.at("profile_overrides"),reserve_mapped);
        }
    };
    for (const auto& record : parsed.records) {
        const auto found=metadata.find(record.id);
        if (found==metadata.end() || !found->second.contains("_vertex_ifc_assembly_source")) continue;
        try {
            ledger.begin_attempt();
            const auto& p=found->second;
            const auto& tag=p.at("_vertex_ifc_assembly_source");
            // Version 1 did not bind actual parts to the source roster.
            if (tag.is_object() && tag.value("version",0)==1) {
                add_diagnostic(result.diagnostics,"#"+std::to_string(record.id),record.type,
                    "independent_assembly_legacy_roster_not_reconstructed");
                continue;
            }
            require(tag.is_object() && tag.size()==11 && tag.at("version").is_number_integer() && tag.at("version")==2);
            auto source=corner_source(tag,"assembly_instance");
            auto source_catalog=corner_source(tag.at("catalog"),"assembly_model");
            require(tag.at("catalog").size()==5 && source.id!=source_catalog.id && source_ids.at(source.id)==1);
            for (const auto& [key,value] : source.properties.items()) require(p.contains(key) && p.at(key)==value);
            const auto fields=split_top_level(record.args,count,limits);
            require(record.type=="IFCELEMENTASSEMBLY" && fields.size()==10 &&
                fields[4]=="'Independent profile assembly'" && fields[6]=="$" && fields[7]=="$" &&
                fields[8]==".NOTDEFINED." && fields[9]==".USERDEFINED." &&
                decode_string(fields[2],limits)==source.id && product_guids.at(decode_string(fields[0],limits))==1 &&
                !parents.contains(record.id) && !materials.contains(record.id) && contained.contains(record.id) &&
                contained.at(record.id).size()==1 && !relations.fill_use.contains(record.id) &&
                !relations.roof_voids.contains(record.id) && !relations.void_parents.contains(record.id));
            const auto frame=product_frame(parsed,fields,count,limits); require(frame.has_value());
            const auto& rows=tag.at("profiles");
            require(rows.is_array() && !rows.empty() && rows.size()<=4096);
            // Admit the complete original catalog, including unused types and
            // embedded rows, before any semantic model decode. Repeated model
            // validation and destination admission are already included in the
            // adapter's conservative complete-catalog reservation.
            admit_existing_assembly_catalog_work(source_catalog,catalog_budget);
            for (const auto& type : source_catalog.properties.at("model").at("types"))
                if (type.contains("profiles")) charge_profiles(type.at("profiles"));
            for (const auto& instance : source_catalog.properties.at("model").at("instances")) charge_overrides(instance);
            charge_overrides(source.properties.at("instance"),true);
            const auto decoded=decode_document_assembly_instance(source,expansion_budget);
            require(decoded.assembly_catalog_id==source_catalog.id);
            (void)AssemblyModel::from_json(source_catalog.properties.at("model"));
            // No unproved embedded instance, owner reference, organization or
            // asset becomes active. Definition rows and their scoped identities
            // stay exact; each root receives its own private catalog owner.
            Entity catalog{source_catalog.id,"assembly_model",{{"model",source_catalog.properties.at("model")}},false};
            catalog.properties.at("model").at("instances")=Json::array();
            AssemblyDocumentEntities local;
            require(local.emplace(catalog.id,catalog).second && local.emplace(source.id,source).second);
            const auto expansion=expand_document_assembly_instance(source,local,expansion_budget);
            require(expansion.profiles.size()==rows.size() &&
                tag.at("geometric_volume_m3")==Json(expansion.volume_m3) &&
                tag.at("declared_quantities")==assembly_quantity_provenance(expansion) &&
                tag.at("material_volumes_m3")==Json(expansion.material_volumes_m3));
            std::map<std::string,std::string> names;
            for (const auto& m : catalog.properties.at("model").at("materials"))
                require(names.emplace(m.at("id").get<std::string>(),m.at("name").get<std::string>()).second);
            std::set<int> consumed{record.id}, children;
            std::optional<int> cohort_context;
            for (std::size_t i=0; i<rows.size(); ++i) {
                const auto& row=rows[i]; require(row.is_object() && row.size()==7 && row.at("child_product").is_number_integer());
                const auto child=row.at("child_product").get<int>();
                require(children.insert(child).second && child!=record.id);
                auto expected_row=assembly_profile_provenance(expansion.profiles[i]); expected_row["child_product"]=child;
                require(row==expected_row && parents.contains(child) && parents.at(child)==std::vector<int>{record.id} &&
                    !contained.contains(child) && !relations.fill_use.contains(child) &&
                    !relations.void_parents.contains(child) && !relations.roof_voids.contains(child) &&
                    metadata.contains(child) && meshes.contains(child));
                const auto* actual=find_record(parsed,child); require(actual && actual->type=="IFCBUILDINGELEMENTPROXY");
                const auto child_fields=split_top_level(actual->args,count,limits);
                require(child_fields.size()==9 && child_fields[4]=="$" && child_fields[7]=="$" && child_fields[8]==".ELEMENT." &&
                    decode_string(child_fields[2],limits)==expansion.profiles[i].profile.id &&
                    product_guids.at(decode_string(child_fields[0],limits))==1);
                const auto child_frame=product_frame(parsed,child_fields,count,limits);
                require(child_frame && same_frame(*frame,*child_frame));
                // product_meshes proved the body/context shape. Also prove that
                // this exact context belongs to the actual metre project.
                const auto shape_id=reference(child_fields[6]); require(shape_id.has_value());
                const auto* shape=find_record(parsed,*shape_id); require(shape!=nullptr);
                const auto shape_fields=split_top_level(shape->args,count,limits);
                const auto representations=list_references(shape_fields.at(2),count,limits);
                require(representations.size()==1);
                const auto* representation=find_record(parsed,representations.front()); require(representation!=nullptr);
                const auto representation_fields=split_top_level(representation->args,count,limits);
                const auto context=reference(representation_fields.at(0));
                require(context && project_contexts.contains(*context) && (!cohort_context || *cohort_context==*context));
                cohort_context=context;
                require(metadata.at(child)==Json{{"_vertex_ifc_assembly_profile",{{"version",1},
                    {"assembly_product",record.id},{"ordinal",i},{"provenance",row}}}});
                const auto material=expansion.profiles[i].material_id;
                if (material) {
                    require(materials.contains(child) && materials.at(child).size()==1 && names.contains(*material));
                    const auto* actual_material=find_record(parsed,materials.at(child).front());
                    require(actual_material && actual_material->type=="IFCMATERIAL");
                    const auto material_fields=split_top_level(actual_material->args,count,limits);
                    require(material_fields.size()==3 && material_fields[1]=="$" && material_fields[2]=="$" &&
                        decode_string(material_fields[0],limits)==names.at(*material));
                } else require(!materials.contains(child));
                auto work=expansion.profiles[i].profile.outer.size();
                for (const auto& hole : expansion.profiles[i].profile.holes) work+=hole.size();
                ledger.geometry.charge(work); ledger.geometry.charge_cross(work); ledger.geometry.charge_cross(work);
                std::size_t vertices=0, triangles=0;
                for (const auto& mesh : meshes.at(child)) { vertices+=mesh.vertices.size(); triangles+=mesh.triangles.size(); }
                require(vertices && triangles);
                if (vertices>ledger.vertices || triangles>ledger.triangles) NativeReconstructionLedger::exhausted();
                ledger.vertices-=vertices; ledger.triangles-=triangles;
                const auto expected=corner_world_mesh(independent_assembly_profile_mesh(expansion.profiles[i],vertices,triangles),*frame);
                require(matching_meshes(meshes.at(child),expected)); consumed.insert(child);
            }
            for (const auto& [child,owners] : parents) {
                if (std::find(owners.begin(),owners.end(),record.id)!=owners.end()) require(children.contains(child));
                for (const auto parent : owners) require(!children.contains(parent));
            }
            for (const auto& [id,child_properties] : metadata) {
                const auto child_tag=child_properties.find("_vertex_ifc_assembly_profile");
                if (child_tag!=child_properties.end() && child_tag->is_object() &&
                    child_tag->contains("assembly_product") && child_tag->at("assembly_product")==record.id)
                    require(children.contains(id));
            }
            Entity owner{source.id,"assembly_instance",{{"version",source.properties.at("version")},
                {"form",source.properties.at("form")},{"assembly_catalog_id",catalog.id},
                {"instance",source.properties.at("instance")}},false};
            const AssemblyTransform placement{{frame->origin.x,frame->origin.y,frame->origin.z},
                std::atan2(frame->x.y,frame->x.x),1.0,false,1.0};
            auto pose=decoded;
            pose.instance.root_transform=compose_assembly_transform(placement,*decoded.instance.root_transform);
            owner=encode_document_assembly_instance(owner,pose);
            const auto root_id="ifc-"+std::to_string(record.id), catalog_id=root_id+"-assembly-catalog";
            owner=remap_independent_assembly_instance(owner,{{source.id,root_id},{catalog.id,catalog_id}});
            catalog.id=catalog_id;
            const Json provenance{{"ifc_source",{{"record_id",record.id},{"record_type",record.type},{"arguments",record.args}}},
                {"ifc_vertex_properties",p}};
            owner.extensions=provenance; catalog.extensions=provenance;
            // This cohort has no active references beyond its private catalog.
            // Admit its pair once; replaying every earlier catalog per success
            // would multiply their already-reserved work. Complete composition
            // is validated by the final graph pass and worker-response boundary.
            require(Document::create(std::vector<Entity>{owner,catalog}).snapshot().is_editable());
            auto entities=result.entities;
            bool replaced=false;
            for (auto& entity : entities) if (entity.id==root_id) { require(!replaced); entity=owner; replaced=true; }
            require(replaced && std::none_of(entities.begin(),entities.end(),[&](const auto& e){return e.id==catalog_id;}));
            std::erase_if(entities,[&](const Entity& e){
                return children.contains(e.extensions.at("ifc_source").at("record_id").get<int>());
            });
            entities.push_back(std::move(catalog));
            result.entities=std::move(entities);
            std::erase_if(result.diagnostics,[&](const auto& d){return std::any_of(consumed.begin(),consumed.end(),
                [&](int id){return d.source_id=="#"+std::to_string(id);});});
            add_diagnostic(result.diagnostics,"#"+std::to_string(record.id),record.type,
                "independent_assembly_context_retained_not_reconstructed");
        } catch (const std::exception& error) {
            const std::string_view message=error.what();
            add_diagnostic(result.diagnostics,"#"+std::to_string(record.id),record.type,
                message.find("budget")!=std::string_view::npos ?
                    "independent_assembly_reconstruction_budget_exceeded" : "independent_assembly_geometry_metadata_inconsistent");
        }
    }
}
#endif

} // namespace

IfcProjectExportResult export_project_ifc(const DocumentSnapshot& document,
                                          const IfcExchangeLimits& limits) {
    validate_limits(limits);
    IfcProjectExportResult result;
    try { validate_corner_window_state(document.entities()); }
    catch (const std::exception&) {
        add_diagnostic(result.diagnostics,{},"PROJECT","corner_window_source_graph_inconsistent");
        return result;
    }
    ConstraintPhaseScope scope;
    try {
        // Saved registry choices are evaluated against the complete immutable
        // source; filtering a Document would lose membership and proof evidence.
        scope = constraint_phase_scope(document.entities());
    } catch (const std::exception&) {
        add_diagnostic(result.diagnostics, {}, "PROJECT", "active_design_scope_not_representable");
        return result;
    }
    for (const auto& [id, entity] : document.entities()) {
        if (!entity.properties.is_object()) continue;
        if (entity.type == "opening") {
            const auto host_id = entity.properties.find("wall_id");
            if (host_id == entity.properties.end() || !host_id->is_string()) continue;
            const auto host = document.entities().find(host_id->get_ref<const std::string&>());
            if (host != document.entities().end() && host->second.type == "wall" &&
                scope.inactive_owner_ids.contains(host->first)) scope.inactive_owner_ids.insert(id);
        } else if (entity.type == "railing") {
            const auto host = entity.properties.find("host");
            if (host == entity.properties.end() || !host->is_object()) continue;
            const auto stair_id = host->find("stair_id");
            if (stair_id == host->end() || !stair_id->is_string()) continue;
            const auto stair = document.entities().find(stair_id->get_ref<const std::string&>());
            if (stair != document.entities().end() && stair->second.type == "stair" &&
                scope.inactive_owner_ids.contains(stair->first)) scope.inactive_owner_ids.insert(id);
        }
    }
    for (const auto& [id, entity] : document.entities()) {
        if (entity.type == "model_phases") {
            // This exchange represents one saved design. Do not transport an
            // alternative registry as a carrier that could activate other owners.
            scope.inactive_owner_ids.insert(id);
        } else if (entity.type == "wall_join" || entity.type == "roof_join") {
            const auto members = entity.properties.find(entity.type == "wall_join" ? "wall_ids" : "roof_ids");
            if (members != entity.properties.end() && members->is_array() &&
                std::any_of(members->begin(), members->end(), [&](const Json& member) {
                    return member.is_string() && scope.inactive_owner_ids.contains(member.get_ref<const std::string&>());
                })) scope.inactive_owner_ids.insert(id);
        }
    }
    const bool authored_spatial=std::any_of(document.entities().begin(),document.entities().end(),[&](const auto& item){
        return item.second.type=="property" && !scope.inactive_owner_ids.contains(item.first);
    });
    ExportContext context(limits,authored_spatial);
    context.inactive_design_ids = std::move(scope.inactive_owner_ids);
    for (const auto& [id, entity] : document.entities()) {
        if (context.inactive_design_ids.contains(id)) {
            add_diagnostic(result.diagnostics, id, entity.type, "inactive_design_evidence_not_representable");
            continue;
        }
        if (entity.type == "opening" && entity.properties.is_object()) {
            const auto host = entity.properties.find("wall_id");
            if (host != entity.properties.end() && host->is_string())
                context.hosted_openings[host->get<std::string>()].push_back(&entity);
        }
        if (entity.type == "corner_window") {
            try {
                const auto corner = parse_corner_window(entity);
                for (const auto& host : corner.wall_ids) context.corner_hosts.insert(host);
            } catch (const std::exception&) {
                add_diagnostic(result.diagnostics,id,entity.type,"native_corner_window_metadata_invalid");
            }
        }
    }
    std::vector<std::string> site_ids;
    site_ids.reserve(document.entities().size());
    // Annotation owners are containers of independently scoped children, not
    // physical model owners. IFC currently retains their exact inert source only.
    for (const auto& [id,e]:document.entities())
        if (e.type != "annotation_state" && !context.inactive_design_ids.contains(id)) site_ids.push_back(id);
    try { context.site_placements=resolve_site_presentations(document,site_ids); }
    catch (const std::exception&) {
        add_diagnostic(result.diagnostics,{},"PROJECT","site_frame_batch_not_exported");
    }
#ifdef SKETCH_IFC_NATIVE_GEOMETRY
    try {
        AssemblyExpansionBudget assembly_budget;
        context.assembly_expansions=expand_document_assembly_instances(document.entities(),assembly_budget);
    } catch (const std::exception&) {
        add_diagnostic(result.diagnostics,{},"PROJECT","independent_assembly_expansion_not_exported");
    }
#endif
    export_spatial_hierarchy(document,context,result.diagnostics);
    std::set<std::string,std::less<>> unsupported_join_members;
    for (const auto& [id,e]:document.entities()) if (!context.inactive_design_ids.contains(id) &&
        (e.type=="wall_join" || e.type=="roof_join")) {
        const auto members=e.properties.find(e.type=="wall_join" ? "wall_ids" : "roof_ids");
        if (members!=e.properties.end() && members->is_array())
            for (const auto& member:*members) if (member.is_string()) unsupported_join_members.insert(member.get<std::string>());
    }
#ifdef SKETCH_IFC_NATIVE_GEOMETRY
    context.fresh_stair_proofs = fresh_stair_export_clusters(document);
#endif
#ifdef SKETCH_PHYSICAL_ROOMS
    const auto physical_rooms = physical_wall_room_checks(document);
#endif
    // Joins publish before members/openings so member aliases and void ownership
    // do not depend on source-ID lexical order. Failed joins leave all aliases
    // absent and their complete source members remain inert references.
    std::vector<const Entity*> export_order;
    for (const auto& [id, entity] : document.entities()) {
        if (context.inactive_design_ids.contains(id)) continue;
        if (entity.type == "wall_join" || entity.type == "roof_join") export_order.push_back(&entity);
    }
    for (const auto& [id, entity] : document.entities()) {
        if (context.inactive_design_ids.contains(id)) continue;
        if (entity.type != "wall_join" && entity.type != "roof_join" && entity.type != "corner_window")
            export_order.push_back(&entity);
    }
    for (const auto& [id,entity] : document.entities())
        if (entity.type == "corner_window" && !context.inactive_design_ids.contains(id)) export_order.push_back(&entity);
    for (const auto* source_entity : export_order) {
        const auto& entity = *source_entity;
        const auto& id = entity.id;
        if (entity.type == "opening" && entity.properties.contains("corner_window_id")) continue;
        context.authored_entity=&entity;
        context.presentation={}; context.placement=context.world_placement;
        if (entity.type == "annotation_state") {
            // No child geometry is emitted here. Never infer one frame from the
            // owner or a referenced target; any future child route must use the
            // typed annotation-child resolver and each child's own layer.
            context.default_hierarchy();
            export_native_reference(entity, context, result.diagnostics);
            continue;
        }
        bool placed=false;
        try {
            context.presentation=context.site_placements.at(id);
            const auto& drawing=context.presentation.drawing_context;
            const auto spatial=!drawing.floor_id.empty() ? drawing.floor_id :
                !drawing.building_id.empty() ? drawing.building_id : drawing.property_id;
            if (!spatial.empty()) {
                require(context.spatial_ids.contains(spatial));
                context.storey=context.spatial_ids.at(spatial);
            } else if (authored_spatial) {
                const auto site=std::find_if(document.entities().begin(),document.entities().end(),[&](const auto& item){
                    return item.second.type=="property" && context.spatial_ids.contains(item.first);
                });
                if (site!=document.entities().end()) context.storey=context.spatial_ids.at(site->first);
                else context.default_hierarchy();
            } else context.default_hierarchy();
            const auto& t=context.presentation.forward;
            if (std::abs(t.translation_m.x)>kTolerance || std::abs(t.translation_m.y)>kTolerance ||
                std::abs(t.translation_m.z)>kTolerance || std::abs(t.rotation_radians)>kTolerance)
                context.placement=context.rigid_placement(t);
            placed=true;
        } catch (const std::exception&) {
            add_diagnostic(result.diagnostics,id,entity.type,"site_frame_not_exported");
            // This identity placement is only for the inert source carrier.
            // No active source geometry can pass the refused frame below.
            context.presentation={}; context.default_hierarchy();
        }
        const PhysicalWallRoomCheck* physical_room = nullptr;
#ifdef SKETCH_PHYSICAL_ROOMS
        if (const auto found = physical_rooms.find(id); found != physical_rooms.end()) physical_room = &found->second;
#endif
        if (placed) {
            const auto host=entity.type=="opening" ? entity.properties.value("wall_id",std::string{}) : std::string{};
            if (unsupported_join_members.contains(id)) {
                if (!context.product_ids.contains(id))
                    add_diagnostic(result.diagnostics,id,entity.type,"joined_member_geometry_withheld");
            } else if (unsupported_join_members.contains(host) && !context.product_ids.contains(host))
                add_diagnostic(result.diagnostics,id,entity.type,"joined_host_geometry_withheld");
            else {
                // A manufactured opening owns its void and fill as one export.
                // Fill tessellation can refuse after the void has been written;
                // rewind that occurrence before retaining its inert source.
                const auto checkpoint = context.builder.checkpoint();
                const auto ordinal = context.ordinal, vertices = context.mesh_vertices,
                    triangles = context.mesh_triangles, metadata_bytes = context.retained_metadata_charge;
                const auto diagnostic_count = result.diagnostics.size(), opening_links = context.opening_host_links.size();
                const auto contained = context.contained_products.find(context.storey);
                const bool had_containment = contained != context.contained_products.end();
                const auto contained_count = had_containment ? contained->second.size() : 0;
                const auto prior_product = context.product_ids.find(id);
                const auto prior_id = prior_product == context.product_ids.end() ? std::optional<int>{} : prior_product->second;
                try {
                    const auto resolved=resolve_vertical_placement(document,entity);
#ifdef SKETCH_IFC_NATIVE_GEOMETRY
                    if (entity.type == "corner_window") export_corner_batch(document,context,result.diagnostics);
                    else
#endif
                        export_product(document,resolved,context,result.diagnostics,physical_room);
                } catch (const std::exception&) {
                    if (entity.type == "opening") {
                        context.builder.rollback(checkpoint);
                        context.ordinal = ordinal; context.mesh_vertices = vertices; context.mesh_triangles = triangles;
                        context.retained_metadata_charge = metadata_bytes;
                        context.opening_host_links.resize(opening_links);
                        if (had_containment) context.contained_products.at(context.storey).resize(contained_count);
                        else context.contained_products.erase(context.storey);
                        if (prior_id) context.product_ids[id] = *prior_id;
                        else context.product_ids.erase(id);
                        result.diagnostics.resize(diagnostic_count);
                    }
                    add_diagnostic(result.diagnostics,id,entity.type,"local_geometry_not_exported");
                }
            }
        }
        // Retain the native source descriptor as well as the interoperable
        // footprint, including when stale geometry is withheld.
        if (entity.type == "room_boundary" && entity.extensions.contains("physical_wall_room") && context.product_ids.contains(id))
            export_native_reference(entity, context, result.diagnostics);
        if (!context.product_ids.contains(id) &&
            (entity.required || (!result.diagnostics.empty() && result.diagnostics.back().source_id == id) ||
             entity.type == "wall" || entity.type == "slab" ||
             entity.type == "opening" || entity.type == "roof" || entity.type == "room" ||
             entity.type == "stair" || entity.type == "railing" || entity.type == "corner_window" ||
             entity.type == "ifc_reference" ||
             entity.type == "building" || entity.type == "floor" || entity.type == "property"))
            export_native_reference(entity, context, result.diagnostics);
    }
    for (const auto& [id,entity] : document.entities())
        if (entity.type == "opening" && entity.properties.contains("corner_window_id") &&
            !context.inactive_design_ids.contains(id) && !context.product_ids.contains(id))
        {
            context.authored_entity=&entity; context.presentation={}; context.placement=context.world_placement;
            if (context.site_placements.contains(id)) {
                context.presentation=context.site_placements.at(id);
                context.placement=context.rigid_placement(context.presentation.forward);
            }
            export_native_reference(entity,context,result.diagnostics);
        }
    for (const auto& [rail_id, stair_id] : context.railing_host_links) {
        const auto rail = context.product_ids.find(rail_id);
        const auto stair = context.product_ids.find(stair_id);
        if (rail == context.product_ids.end()) continue;
        if (stair == context.product_ids.end()) {
            // Keep the rail's own context, even when its host was withheld.
            const auto& p=context.site_placements.at(rail_id);
            const auto floor=context.spatial_ids.find(p.drawing_context.floor_id);
            if (floor!=context.spatial_ids.end()) context.storey=floor->second;
            else context.default_hierarchy();
            context.contain(rail->second);
            add_diagnostic(result.diagnostics, rail_id, "railing", "native_railing_host_not_exported");
        } else context.aggregate(stair->second, rail->second, "stair-railing:" + rail_id);
    }
    for (const auto& [spatial_id, contained] : context.contained_products) if (!contained.empty()) {
        std::string products;
        for (const auto id : contained) {
            if (!products.empty()) products += ',';
            products += ref(id);
        }
        context.builder.add("IFCRELCONTAINEDINSPATIALSTRUCTURE",
            context.root("containment:"+std::to_string(spatial_id), "") + ",(" + products + ")," + ref(spatial_id));
    }
    for (const auto& [opening_id, host_id] : context.opening_host_links) {
        const auto opening = context.product_ids.find(opening_id);
        const auto host = context.product_ids.find(host_id);
        if (opening == context.product_ids.end() || host == context.product_ids.end()) {
            add_diagnostic(result.diagnostics, opening_id, "opening",
                           "opening_host_relationship_not_exported");
            continue;
        }
        const auto global_id = step_string(
            guid_for("void:" + opening_id + ":" + host_id, ++context.ordinal), limits);
        context.builder.add("IFCRELVOIDSELEMENT",
            global_id + "," + ref(context.owner_history) + ",$,$," +
            ref(host->second) + "," + ref(opening->second));
    }
    try {
        result.step = context.builder.finish();
    } catch (...) {
        add_diagnostic(result.diagnostics, {}, "PROJECT", "mapped_step_not_serializable");
        result.step.clear();
    }
    return result;
}

IfcProjectImportResult import_project_ifc(std::string_view bytes,
                                          const IfcExchangeLimits& limits) {
    const auto parsed = parse_step(bytes, limits);
    IfcProjectImportResult result;
    std::size_t argument_count = parsed.argument_count;
    std::set<int> retained_metadata_records;
    const auto metadata_by_id = vertex_properties(parsed, argument_count, limits, retained_metadata_records);
    const auto supported_units = metre_units(parsed, argument_count, limits);
#ifdef SKETCH_IFC_NATIVE_GEOMETRY
    NativeReconstructionLedger native_ledger{{0, 0, "ifc_native_reconstruction_budget_exceeded"},
        limits.max_mesh_vertices, limits.max_mesh_triangles};
#endif
    std::map<int, std::vector<IfcNativeMesh>> meshes_by_id;
    std::size_t mesh_vertices = 0, mesh_triangles = 0;
    for (const auto& record : parsed.records) {
        if (!is_product(record.type)) continue;
#ifdef SKETCH_IFC_NATIVE_GEOMETRY
        if (!supported_units && metadata_by_id.contains(record.id)) {
            const auto& metadata = metadata_by_id.at(record.id);
            if (native_mesh_role(metadata, "wall") || native_mesh_role(metadata, "void") ||
                native_mesh_role(metadata, "fill") ||
                (record.type == "IFCROOF" && native_mesh_role(metadata, "roof")) ||
                (record.type == "IFCSPACE" && native_mesh_role(metadata, "room")))
                add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                    "native_project_length_units_not_reconstructed");
        }
#endif
        if (!supported_units) continue;
        const auto metadata = metadata_by_id.find(record.id);
        const bool corner_frame = metadata != metadata_by_id.end() &&
            (metadata->second.contains("_vertex_ifc_corner_host") || metadata->second.contains("_vertex_ifc_corner_cut") ||
                metadata->second.contains("_vertex_ifc_corner_part") || metadata->second.contains("_vertex_ifc_assembly_profile"));
        if (auto mesh = product_meshes(parsed, record, argument_count, limits, mesh_vertices, mesh_triangles,corner_frame))
            meshes_by_id.emplace(record.id, std::move(*mesh));
    }
    if (!supported_units) add_diagnostic(result.diagnostics, {}, "PROJECT", "length_units_not_reconstructed");
#ifdef SKETCH_IFC_NATIVE_GEOMETRY
    NativeRoofRelations roof_relations;
    for (const auto& relation : parsed.records) {
        if (relation.type != "IFCRELVOIDSELEMENT" && relation.type != "IFCRELFILLSELEMENT") continue;
        const auto fields = split_top_level(relation.args, argument_count, limits);
        require(fields.size() == 6);
        const auto a = reference(fields[4]), b = reference(fields[5]);
        require(a && b);
        if (relation.type == "IFCRELVOIDSELEMENT") {
            roof_relations.void_parents[*b].push_back({*a,relation.id});
            roof_relations.roof_voids[*a].push_back(*b);
        }
        else {
            roof_relations.void_fills[*a].push_back({*b,relation.id});
            ++roof_relations.fill_use[*b];
        }
    }
    std::map<int, std::set<int>> admitted_roof_children;
    // Decode stairs first regardless of STEP order. A rail can only bind to a
    // geometrically proved stair through one actual unambiguous IFC aggregate.
    std::map<int, std::vector<int>> aggregate_parents;
    for (const auto& relation : parsed.records) if (relation.type == "IFCRELAGGREGATES") {
        const auto fields = split_top_level(relation.args, argument_count, limits);
        require(fields.size() == 6);
        const auto parent = reference(fields[4]); require(parent.has_value());
        for (const auto child : list_references(fields[5], argument_count, limits))
            aggregate_parents[child].push_back(*parent);
    }
    std::map<int, Entity> admitted_stairs, admitted_rails;
    std::set<std::string> admitted_native_ids;
    for (const auto kind : {"IFCSTAIR", "IFCRAILING"}) for (const auto& record : parsed.records) {
        if (record.type != kind || !metadata_by_id.contains(record.id)) continue;
        const auto& metadata = metadata_by_id.at(record.id);
        if (!metadata.contains("_vertex_ifc_mesh")) continue;
        bool recovered = false;
        try {
            native_ledger.begin_attempt();
            const Entity* host = nullptr;
            const Json* host_metadata = nullptr;
            bool link_valid = true;
            const auto parents = aggregate_parents.find(record.id);
            if (record.type == "IFCRAILING") {
                if (metadata.contains("host")) {
                    link_valid = parents != aggregate_parents.end() && parents->second.size() == 1 &&
                        admitted_stairs.contains(parents->second[0]);
                    if (link_valid) {
                        const auto id = parents->second[0];
                        host = &admitted_stairs.at(id); host_metadata = &metadata_by_id.at(id);
                    }
                } else link_valid = parents == aggregate_parents.end();
            }
            if (supported_units && link_valid && meshes_by_id.contains(record.id)) {
                if (auto candidate = reconstructed_native_stair_or_railing(parsed, record, metadata,
                    meshes_by_id.at(record.id), argument_count, limits, native_ledger, host, host_metadata)) {
                    if (admitted_native_ids.insert(candidate->id).second) {
                        if (record.type == "IFCSTAIR") admitted_stairs.emplace(record.id, std::move(*candidate));
                        else admitted_rails.emplace(record.id, std::move(*candidate));
                        recovered = true;
                    }
                }
            }
        } catch (const std::exception& error) {
            if (std::string_view(error.what()) == "ifc_native_reconstruction_budget_exceeded" ||
                std::string_view(error.what()) == "ifc_mesh_budget_exceeded")
                add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                    "native_stair_or_railing_reconstruction_budget_exceeded");
        }
        if (!recovered) add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
            supported_units ? "native_stair_or_railing_geometry_metadata_inconsistent" :
                "native_project_length_units_not_reconstructed");
    }
    std::map<std::string, std::string> stair_identity_map;
    for (auto& [id, stair] : admitted_stairs) {
        stair_identity_map.emplace(stair.id, "ifc-" + std::to_string(id));
        stair.id = "ifc-" + std::to_string(id);
    }
    for (auto& [id, rail] : admitted_rails) {
        rail.id = "ifc-" + std::to_string(id);
        if (rail.properties.contains("host")) {
            auto& h = rail.properties["host"];
            const auto original = h.at("stair_id").get<std::string>();
            // v1 flights use the stair identity; v2 child identities stay exact.
            if (h.contains("flight_id") && h.at("flight_id") == original)
                h["flight_id"] = stair_identity_map.at(original);
            h["stair_id"] = stair_identity_map.at(original);
        }
    }
#endif
    for (const auto& record : parsed.records) {
        if (is_product(record.type)) {
            if (!supported_units) {
                // Source coordinates have no proved metre interpretation. Keep
                // every product inert, including products without a decoded
                // footprint or Vertex payload. The required source receipt
                // retains the referenced geometry and unit records verbatim.
                const auto metadata = metadata_by_id.find(record.id);
                result.entities.push_back(Entity{"ifc-" + std::to_string(record.id), "ifc_reference",
                    Json{{"ifc_name", product_string(record, 2, argument_count, limits)},
                         {"ifc_type", record.type}}, false,
                    Json{{"ifc_source", {{"record_id", record.id}, {"record_type", record.type},
                                         {"arguments", record.args}}},
                         {"ifc_vertex_properties", metadata == metadata_by_id.end() ? Json::object() : metadata->second}}});
                continue;
            }
            if (metadata_by_id.contains(record.id) &&
                (metadata_by_id.at(record.id).contains("_vertex_ifc_roof_child") ||
                 metadata_by_id.at(record.id).contains("_vertex_ifc_corner_cut") ||
                 metadata_by_id.at(record.id).contains("corner_window_id") ||
                 metadata_by_id.at(record.id).contains("_vertex_ifc_corner_part") ||
                 metadata_by_id.at(record.id).contains("_vertex_ifc_corner_window") ||
                 metadata_by_id.at(record.id).contains("_vertex_ifc_assembly_source") ||
                 metadata_by_id.at(record.id).contains("_vertex_ifc_assembly_profile"))) {
                // A nested roof fill/void has no independent editable route.
                // Until its owning roof passes the whole product proof keep
                // both the foreign body and semantic provenance inert.
                result.entities.push_back(Entity{"ifc-" + std::to_string(record.id), "ifc_reference",
                    Json{{"ifc_name",product_string(record,2,argument_count,limits)},{"ifc_type",record.type}}, false,
                    Json{{"ifc_source",{{"record_id",record.id},{"record_type",record.type},{"arguments",record.args}}},
                        {"ifc_vertex_properties",metadata_by_id.at(record.id)}}});
                add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                    metadata_by_id.at(record.id).contains("_vertex_ifc_roof_child") ?
                        "roof_skylight_semantics_not_reconstructed" :
                        metadata_by_id.at(record.id).contains("_vertex_ifc_assembly_source") ||
                        metadata_by_id.at(record.id).contains("_vertex_ifc_assembly_profile") ?
                            "independent_assembly_cohort_not_reconstructed" : "corner_window_cohort_not_reconstructed");
                continue;
            }
#ifdef SKETCH_IFC_NATIVE_GEOMETRY
            if (admitted_stairs.contains(record.id) || admitted_rails.contains(record.id)) {
                auto candidate = admitted_stairs.contains(record.id) ? admitted_stairs.at(record.id) : admitted_rails.at(record.id);
                auto context = metadata_by_id.at(record.id);
                if (detach_native_context(context) || context.erase("vertical_placement") != 0 ||
                    context.at("_vertex_ifc_entity").at("required").get<bool>())
                    add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                        "native_context_retained_not_reconstructed");
                result.entities.push_back(std::move(candidate));
                continue;
            }
            if (record.type == "IFCROOF" || record.type == "IFCSPACE") {
                bool reconstructed = false;
                if (supported_units && meshes_by_id.contains(record.id) && metadata_by_id.contains(record.id)) {
                    try {
                        std::set<int> consumed;
                        if (auto candidate = reconstructed_native_roof_or_room(parsed, record,
                            metadata_by_id.at(record.id), meshes_by_id.at(record.id), argument_count, limits, native_ledger,
                            metadata_by_id, meshes_by_id, roof_relations, consumed)) {
                            if (!consumed.empty()) admitted_roof_children.emplace(record.id,std::move(consumed));
                            const auto& native = metadata_by_id.at(record.id);
                            auto context = native;
                            if (detach_native_context(context) ||
                                native.at("_vertex_ifc_entity").at("required").get<bool>())
                                add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                                    "native_context_retained_not_reconstructed");
                            result.entities.push_back(std::move(*candidate));
                            reconstructed = true;
                        }
                    } catch (const std::exception& error) {
                        if (std::string_view(error.what()) == "ifc_native_reconstruction_budget_exceeded" ||
                            std::string_view(error.what()) == "ifc_mesh_budget_exceeded")
                            add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                                "native_roof_or_room_reconstruction_budget_exceeded");
                    }
                }
                if (reconstructed) continue;
                if (metadata_by_id.contains(record.id) &&
                    native_mesh_role(metadata_by_id.at(record.id), record.type == "IFCROOF" ? "roof" : "room"))
                    add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                        "native_roof_or_room_geometry_metadata_inconsistent");
            }
            if (supported_units && record.type == "IFCWALL" && meshes_by_id.contains(record.id) &&
                metadata_by_id.contains(record.id) && native_mesh_role(metadata_by_id.at(record.id), "wall")) {
                const auto& metadata = metadata_by_id.at(record.id);
                try {
                    Entity candidate{"ifc-" + std::to_string(record.id), "wall", metadata};
                    const auto wall = native_wall(candidate);
                    if (matching_meshes(meshes_by_id.at(record.id), ifc_native_wall_mesh(wall,
                        limits.max_mesh_vertices, limits.max_mesh_triangles))) {
                        Json active{{"baseline", metadata.at("baseline")}, {"thickness_m", wall.thickness},
                            {"height_m", wall.height}, {"elevation_m", wall.elevation},
                            {"classification", "ifc_wall_axis"}, {"ifc_type", record.type},
                            {"ifc_name", product_string(record, 2, argument_count, limits)}};
                        if (wall.slope_rise) active["slope_rise_m"] = *wall.slope_rise;
                        if (wall.top_gradient_m_per_m)
                            active["top_plane"] = wall_top_plane_json(*wall.top_gradient_m_per_m);
                        if (metadata.contains("layers")) {
                            auto layers = parse_wall_layers(metadata.at("layers"), wall.thickness);
                            for (auto& layer : layers) layer.material.reset();
                            active["layers"] = wall_layers_json(layers);
                        }
                        candidate.properties = std::move(active);
                        candidate.extensions = {{"ifc_source", {{"record_id", record.id},
                            {"record_type", record.type}, {"arguments", record.args}}},
                            {"ifc_vertex_properties", metadata}};
                        result.entities.push_back(std::move(candidate));
                        continue;
                    }
                } catch (const std::exception&) { }
                add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                    "native_mesh_metadata_inconsistent");
            }
#endif
            const auto geometry = geometry_for(parsed, record, result.diagnostics,
                                               argument_count, limits);
            if (!geometry.boundary) {
                add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                              "product_geometry_missing");
                if (const auto metadata = metadata_by_id.find(record.id); metadata != metadata_by_id.end()) {
                    result.entities.push_back(Entity{"ifc-" + std::to_string(record.id), "ifc_reference",
                        Json{{"ifc_name", product_string(record, 2, argument_count, limits)},
                             {"ifc_type", record.type}}, false,
                        Json{{"ifc_source", {{"record_id", record.id}, {"record_type", record.type},
                                             {"arguments", record.args}}},
                             {"ifc_vertex_properties", metadata->second}}});
                }
                continue;
            }
            const auto name = product_string(record, 2, argument_count, limits);
            const auto description = product_string(record, 3, argument_count, limits);
            std::string classification = "ifc_product";
            if (record.type == "IFCWALL" || record.type == "IFCWALLSTANDARDCASE") classification = "ifc_wall_axis";
            else if (record.type == "IFCSLAB") classification = "ifc_slab";
            else if (record.type == "IFCROOF") classification = "ifc_roof";
            else if (record.type == "IFCSPACE") classification = "ifc_space";
            else if (record.type == "IFCCOLUMN") classification = "ifc_column";
            else if (record.type == "IFCBEAM") classification = "ifc_beam";
            else if (record.type == "IFCDOOR" || record.type == "IFCWINDOW" ||
                     record.type == "IFCOPENINGELEMENT") classification = "ifc_opening";
            else if (record.type == "IFCBUILDINGELEMENTPROXY" && description.rfind("boundary:", 0) == 0)
                classification = description.substr(std::string("boundary:").size());
            if (geometry.rotated)
                add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                              "placement_rotation_unsupported");
            Json properties{{"boundary", boundary_json(*geometry.boundary)},
                             {"classification", classification}, {"ifc_type", record.type}};
            if (!name.empty()) properties["ifc_name"] = name;
            if (!description.empty()) properties["ifc_description"] = description;
            if (geometry.depth) properties["ifc_extrusion_depth_m"] = *geometry.depth;
            properties["elevation_m"] = geometry.elevation;
            std::string entity_type = "boundary";
            const auto metadata_entry = metadata_by_id.find(record.id);
            const auto metadata = metadata_entry == metadata_by_id.end() ? Json::object() : metadata_entry->second;
            if (supported_units && !geometry.rotated && geometry.reliable && classification == "ifc_wall_axis") {
                const auto thickness = positive_property(metadata, "thickness_m");
                const auto height = positive_property(metadata, "height_m");
                const auto axis = reconstructed_wall_axis(geometry, metadata);
                if (thickness && height && axis && !same_point(axis->start, axis->end)) {
                    // An extrusion cannot establish a nonflat retained top.
                    // Activate only strictly decoded, geometrically flat plane
                    // metadata; keep incompatible native metadata as evidence.
                    bool supported_top = true;
                    try {
                        Wall decoded{"ifc-" + std::to_string(record.id), *axis, *thickness,
                                     *height, geometry.elevation};
                        const Entity metadata_source{decoded.id,"wall",metadata};
                        std::string top_error;
                        if (!read_document_wall_top_profile(metadata_source,decoded,top_error))
                            throw std::invalid_argument(top_error);
                        validate_wall_semantics(decoded);
                        const auto gradient = wall_top_gradient(decoded);
                        supported_top = gradient.x == 0.0 && gradient.y == 0.0;
                        if (supported_top) {
                            if (decoded.slope_rise) properties["slope_rise_m"] = *decoded.slope_rise;
                            if (decoded.top_gradient_m_per_m)
                                properties["top_plane"] = wall_top_plane_json(*decoded.top_gradient_m_per_m);
                        }
                    } catch (const std::exception&) { supported_top = false; }
                    if (supported_top) entity_type = "wall";
                    else add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                                        "wall_top_plane_not_reconstructed");
                    properties["baseline"] = boundary_json(Boundary{*axis})[0];
                    properties["thickness_m"] = *thickness;
                    properties["height_m"] = *height;
                    if (metadata.contains("layers")) {
                        try {
                            auto layers = parse_wall_layers(metadata.at("layers"), *thickness);
                            bool retained_materials = false;
                            for (auto& layer : layers) {
                                retained_materials = retained_materials || layer.material.has_value();
                                layer.material.reset();
                            }
                            properties["layers"] = wall_layers_json(layers);
                            if (retained_materials)
                                add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                                               "wall_material_references_retained");
                        } catch (const std::exception&) {
                            add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                                           "wall_layers_not_reconstructed");
                        }
                    }
                } else {
                    add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                                   "wall_dimensions_not_reconstructed");
                }
            } else if (supported_units && !geometry.rotated && geometry.reliable && classification == "ifc_slab" && geometry.depth &&
                       geometry.boundary->size() >= 3 &&
                       same_point(geometry.boundary->back().end, geometry.boundary->front().start)) {
                const auto fields = split_top_level(record.args, argument_count, limits);
                const auto kind = fields.size() > 8 ? upper(fields[8]) : "$";
                if (kind == ".FLOOR." || kind == ".BASESLAB.") {
                    entity_type = "slab";
                    properties["thickness_m"] = *geometry.depth;
                    properties["holes"] = Json::array();
                    properties["element_kind"] = kind == ".BASESLAB." ? "foundation" : "floor";
                    if (metadata.contains("element_kind") && metadata["element_kind"].is_string()) {
                        const auto native_kind = metadata["element_kind"].get<std::string>();
                        if (native_kind == "slab" || native_kind == "floor" || native_kind == "ceiling" || native_kind == "foundation")
                            properties["element_kind"] = native_kind;
                    }
                } else {
                    add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                                   "slab_kind_not_reconstructed");
                }
            } else if (supported_units && !geometry.rotated && geometry.reliable &&
                       classification == "ifc_column" && geometry.depth && metadata.is_object()) {
                const auto read_vec3_meta = [&](const char* key) -> std::optional<Point3> {
                    const auto found = metadata.find(key);
                    if (found == metadata.end() || !found->is_array() || found->size() != 3 ||
                        !(*found)[0].is_number() || !(*found)[1].is_number() || !(*found)[2].is_number())
                        return std::nullopt;
                    const Point3 value{(*found)[0].get<double>(), (*found)[1].get<double>(), (*found)[2].get<double>()};
                    return bounded_point(value) ? std::optional<Point3>(value) : std::nullopt;
                };
                const auto form = metadata.value("form", std::string{});
                const auto base = read_vec3_meta("base_center_m");
                const auto height = positive_property(metadata, "height_m");
                const double local_rot = metadata.contains("rotation_rad") && metadata.at("rotation_rad").is_number()
                    ? metadata.at("rotation_rad").get<double>() : 0.0;
                const double frame_yaw = std::atan2(geometry.frame.x.y, geometry.frame.x.x);
                if (base && height && std::isfinite(local_rot) &&
                    std::abs(*height - *geometry.depth) <= kTolerance) {
                    const Point3 world_base = world_point(geometry.frame, {base->x, base->y, 0.0});
                    const double rotation = local_rot + frame_yaw;
                    bool matched = false;
                    Json column_props = Json::object();
                    column_props["version"] = 1;
                    column_props["form"] = form;
                    column_props["base_center_m"] = {world_base.x, world_base.y, geometry.elevation};
                    column_props["height_m"] = *height;
                    column_props["rotation_rad"] = rotation;
                    if (form == "rectangular_column" && geometry.boundary->size() == 4) {
                        const auto width = positive_property(metadata, "width_m");
                        const auto col_depth = positive_property(metadata, "depth_m");
                        if (width && col_depth) {
                            const double cos_r = std::cos(rotation);
                            const double sin_r = std::sin(rotation);
                            const double hw = *width * 0.5;
                            const double hd = *col_depth * 0.5;
                            const auto corner = [&](double lx, double ly) {
                                return Vec2{world_base.x + cos_r * lx - sin_r * ly,
                                            world_base.y + sin_r * lx + cos_r * ly};
                            };
                            const Vec2 corners[4] = {corner(-hw, -hd), corner(hw, -hd), corner(hw, hd), corner(-hw, hd)};
                            matched = true;
                            for (std::size_t i = 0; i < 4; ++i) {
                                if (!same_point((*geometry.boundary)[i].start, corners[i]) ||
                                    !same_point((*geometry.boundary)[i].end, corners[(i + 1) % 4])) {
                                    matched = false;
                                    break;
                                }
                            }
                            if (matched) {
                                column_props["width_m"] = *width;
                                column_props["depth_m"] = *col_depth;
                            }
                        }
                    } else if (form == "circular_column" && geometry.boundary->size() >= 12) {
                        const auto radius = positive_property(metadata, "radius_m");
                        if (radius) {
                            matched = true;
                            for (const auto& segment : *geometry.boundary) {
                                const double dist = std::hypot(segment.start.x - world_base.x,
                                                               segment.start.y - world_base.y);
                                if (std::abs(dist - *radius) > 1e-4) {
                                    matched = false;
                                    break;
                                }
                            }
                            if (matched) column_props["radius_m"] = *radius;
                        }
                    }
                    if (matched) {
                        entity_type = "column";
                        properties = std::move(column_props);
                    }
                }
            } else if (supported_units && !geometry.rotated && geometry.reliable &&
                       classification == "ifc_beam" && geometry.depth && metadata.is_object() &&
                       metadata.value("form", std::string{}) == "straight_beam" &&
                       geometry.boundary->size() == 4) {
                const auto read_vec3_meta = [&](const char* key) -> std::optional<Point3> {
                    const auto found = metadata.find(key);
                    if (found == metadata.end() || !found->is_array() || found->size() != 3 ||
                        !(*found)[0].is_number() || !(*found)[1].is_number() || !(*found)[2].is_number())
                        return std::nullopt;
                    const Point3 value{(*found)[0].get<double>(), (*found)[1].get<double>(), (*found)[2].get<double>()};
                    return bounded_point(value) ? std::optional<Point3>(value) : std::nullopt;
                };
                const auto start = read_vec3_meta("start_m");
                const auto end = read_vec3_meta("end_m");
                const auto up = read_vec3_meta("up_dir");
                const auto width = positive_property(metadata, "width_m");
                const auto beam_depth = positive_property(metadata, "depth_m");
                if (start && end && up && width && beam_depth &&
                    std::abs(*beam_depth - *geometry.depth) <= kTolerance &&
                    std::abs(start->z - end->z) <= kTolerance) {
                    const Point3 ws = world_point(geometry.frame, {start->x, start->y, 0.0});
                    const Point3 we = world_point(geometry.frame, {end->x, end->y, 0.0});
                    const double length = std::hypot(we.x - ws.x, we.y - ws.y);
                    if (length > kTolerance) {
                        const Vec2 normal{-(we.y - ws.y) / length * (*width * 0.5),
                                          (we.x - ws.x) / length * (*width * 0.5)};
                        const Vec2 corners[4] = {{ws.x - normal.x, ws.y - normal.y},
                                                 {we.x - normal.x, we.y - normal.y},
                                                 {we.x + normal.x, we.y + normal.y},
                                                 {ws.x + normal.x, ws.y + normal.y}};
                        bool matched = true;
                        for (std::size_t i = 0; i < 4; ++i) {
                            if (!same_point((*geometry.boundary)[i].start, corners[i]) ||
                                !same_point((*geometry.boundary)[i].end, corners[(i + 1) % 4])) {
                                matched = false;
                                break;
                            }
                        }
                        if (matched) {
                            const double center_z = geometry.elevation + *beam_depth * 0.5;
                            entity_type = "beam";
                            properties = Json{
                                {"version", 1},
                                {"form", "straight_beam"},
                                {"start_m", {ws.x, ws.y, center_z}},
                                {"end_m", {we.x, we.y, center_z}},
                                {"up_dir", {up->x, up->y, up->z}},
                                {"width_m", *width},
                                {"depth_m", *beam_depth}
                            };
                        }
                    }
                }
            }
            const auto id = "ifc-" + std::to_string(record.id);
            result.entities.push_back(Entity{id, entity_type, std::move(properties), false,
                Json{{"ifc_source", {{"record_id", record.id}, {"record_type", record.type},
                                     {"arguments", record.args}}}}});
            if (metadata_entry != metadata_by_id.end()) {
                result.entities.back().extensions["ifc_vertex_properties"] = metadata;
                add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                               "vertex_properties_partially_reconstructed");
            }
            continue;
        }
        if (retained_metadata_records.contains(record.id)) continue;
        if (is_relationship(record.type) && record.type != "IFCRELVOIDSELEMENT" &&
            record.type != "IFCRELFILLSELEMENT") {
            add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                          "relationship_not_reconstructed");
        } else if (record.type == "IFCPROPERTYSET" || record.type == "IFCPROPERTYSINGLEVALUE" ||
                   record.type == "IFCMATERIAL" || record.type == "IFCMATERIALLAYER" ||
                   record.type == "IFCMATERIALLAYERSET" || record.type == "IFCINDEXEDPOLYCURVE") {
            add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                          "property_or_geometry_not_reconstructed");
        } else if (!is_structural(record.type) && record.type != "IFCRELVOIDSELEMENT" &&
                   record.type != "IFCRELFILLSELEMENT") {
            add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                          "unsupported_entity");
        }
    }
    std::map<std::string, std::vector<std::pair<std::string, int>>> hosts;
    for (const auto& record : parsed.records) {
        if (record.type != "IFCRELVOIDSELEMENT") continue;
        const auto fields = split_top_level(record.args, argument_count, limits);
        require(fields.size() == 6);
        const auto host = reference(fields[4]);
        const auto opening = reference(fields[5]);
        require(host && opening && find_record(parsed, *host) && find_record(parsed, *opening));
        require(find_record(parsed, *opening)->type == "IFCOPENINGELEMENT");
        const auto host_type = find_record(parsed, *host)->type;
        // Every actual parent participates in ambiguity admission, including
        // parents outside the editable wall subset.
        hosts["ifc-" + std::to_string(*opening)].push_back({"ifc-" + std::to_string(*host), record.id});
        if (host_type != "IFCWALL" && host_type != "IFCWALLSTANDARDCASE") {
            // IFC voids may legally cut slabs and other elements. Retain that
            // relation for the foreign geometry path without inventing a
            // hosted-wall opening or rejecting the entire valid document.
            add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                           "non_wall_void_relation_retained");
            continue;
        }
    }
    std::set<int> reconstructed_relations;
#ifdef SKETCH_IFC_NATIVE_GEOMETRY
    std::map<std::string, Entity, std::less<>> pending_pocket_voids;
#endif
    for (auto& opening : result.entities) {
        if (opening.extensions.contains("ifc_vertex_properties") &&
            (opening.extensions.at("ifc_vertex_properties").contains("_vertex_ifc_corner_cut") ||
                opening.extensions.at("ifc_vertex_properties").contains("corner_window_id"))) continue;
        if (opening.properties.value("classification", "") != "ifc_opening" &&
            opening.properties.value("ifc_type", "") != "IFCOPENINGELEMENT") continue;
        const auto relation = hosts.find(opening.id);
        const Entity* host = nullptr;
        if (relation != hosts.end() && relation->second.size() == 1) {
            const auto found = std::find_if(result.entities.begin(), result.entities.end(), [&](const auto& entity) {
                return entity.id == relation->second.front().first && entity.type == "wall";
            });
            if (found != result.entities.end()) host = &*found;
        }
        const auto footprint = read_boundary(opening);
        const auto baseline = host ? read_baseline(*host) : std::nullopt;
        const auto rotated = std::any_of(result.diagnostics.begin(), result.diagnostics.end(), [&](const auto& diagnostic) {
            return diagnostic.source_id == "#" + std::to_string(opening.extensions["ifc_source"]["record_id"].get<int>()) &&
                   (diagnostic.code == "placement_rotation_unsupported" ||
                    diagnostic.code == "geometry_semantics_not_reconstructed");
        });
        bool recovered = false;
#ifdef SKETCH_IFC_NATIVE_GEOMETRY
        if (supported_units && host && opening.properties.value("ifc_type", "") == "IFCOPENINGELEMENT" &&
            opening.extensions.contains("ifc_vertex_properties")) {
            const auto& metadata = opening.extensions.at("ifc_vertex_properties");
            const auto source_id = opening.extensions.at("ifc_source").at("record_id").get<int>();
            if (native_mesh_role(metadata, "void") && meshes_by_id.contains(source_id)) {
                try {
                    auto candidate = opening; candidate.properties = metadata;
                    const auto operation = native_operation(candidate);
                    const auto wall = operation && operation->kind == DoorOperationKind::pocket_sliding
                        ? native_wall(*host, {&candidate}) : native_wall(*host);
                    const auto cut = native_opening(candidate);
                    if (metadata.contains("_vertex_ifc_host") &&
                        same_native_host(*host, metadata.at("_vertex_ifc_host")) &&
                        metadata.value("wall_id", "") == host->properties.value("ifc_name", "") &&
                        matching_meshes(meshes_by_id.at(source_id), ifc_native_void_mesh(wall, cut,
                            limits.max_mesh_vertices, limits.max_mesh_triangles))) {
                        if (operation && operation->kind == DoorOperationKind::pocket_sliding)
                            pending_pocket_voids.emplace(opening.id, opening);
                        opening.type = "opening";
                        opening.properties["wall_id"] = host->id;
                        opening.properties["offset_m"] = cut.offset;
                        opening.properties["width_m"] = cut.width;
                        opening.properties["sill_m"] = cut.sill;
                        opening.properties["height_m"] = cut.height;
                        opening.properties["opening_kind"] = reconstructed_opening_kind(opening);
                        reconstructed_relations.insert(relation->second.front().second);
                        recovered = true;
                    }
                } catch (const std::exception&) { }
            }
        }
#endif
        if (!recovered && supported_units && baseline && std::abs(baseline->sweep_radians) <= kTolerance &&
            footprint && footprint->size() == 4 && !rotated &&
            opening.properties.contains("ifc_extrusion_depth_m")) {
            const auto length = std::hypot(baseline->end.x - baseline->start.x, baseline->end.y - baseline->start.y);
            const Vec2 tangent{(baseline->end.x - baseline->start.x) / length,
                               (baseline->end.y - baseline->start.y) / length};
            double low = std::numeric_limits<double>::infinity(), high = -low;
            double across_low = low, across_high = high;
            for (const auto& segment : *footprint) {
                const auto dx = segment.start.x - baseline->start.x;
                const auto dy = segment.start.y - baseline->start.y;
                const auto along = dx * tangent.x + dy * tangent.y;
                const auto across = -dx * tangent.y + dy * tangent.x;
                low = std::min(low, along); high = std::max(high, along);
                across_low = std::min(across_low, across); across_high = std::max(across_high, across);
            }
            bool rectangle = same_point(footprint->back().end, footprint->front().start);
            std::set<std::pair<int, int>> corners;
            for (const auto& segment : *footprint) {
                const auto px = segment.start.x - baseline->start.x;
                const auto py = segment.start.y - baseline->start.y;
                const auto u = px * tangent.x + py * tangent.y;
                const auto v = -px * tangent.y + py * tangent.x;
                const auto u_side = std::abs(u - low) <= kTolerance ? 0 : std::abs(u - high) <= kTolerance ? 1 : -1;
                const auto v_side = std::abs(v - across_low) <= kTolerance ? 0 : std::abs(v - across_high) <= kTolerance ? 1 : -1;
                rectangle = rectangle && u_side >= 0 && v_side >= 0 && corners.emplace(u_side, v_side).second;
                const auto dx = segment.end.x - segment.start.x;
                const auto dy = segment.end.y - segment.start.y;
                const auto along = dx * tangent.x + dy * tangent.y;
                const auto across = -dx * tangent.y + dy * tangent.x;
                rectangle = rectangle && (std::abs(along) <= kTolerance || std::abs(across) <= kTolerance) &&
                            std::hypot(dx, dy) > kTolerance;
            }
            const auto sill = opening.properties["elevation_m"].get<double>() - host->properties["elevation_m"].get<double>();
            if (rectangle && low >= -kTolerance && high <= length + kTolerance && high - low > kTolerance &&
                across_high - across_low > kTolerance && std::abs(across_low + across_high) <= kTolerance && sill >= -kTolerance &&
                std::abs(across_high - across_low - host->properties["thickness_m"].get<double>()) <= kTolerance &&
                sill + opening.properties["ifc_extrusion_depth_m"].get<double>() <= host->properties["height_m"].get<double>() + kTolerance) {
                opening.type = "opening";
                opening.properties["wall_id"] = host->id;
                opening.properties["offset_m"] = std::max(0.0, low);
                opening.properties["width_m"] = high - low;
                opening.properties["sill_m"] = std::max(0.0, sill);
                opening.properties["height_m"] = opening.properties["ifc_extrusion_depth_m"];
                opening.properties["opening_kind"] = reconstructed_opening_kind(opening);
                reconstructed_relations.insert(relation->second.front().second);
                recovered = true;
            }
        }
        if (!recovered) add_diagnostic(result.diagnostics,
            "#" + std::to_string(opening.extensions["ifc_source"]["record_id"].get<int>()),
            opening.properties["ifc_type"].get<std::string>(), "opening_host_unbound");
    }
    for (const auto& record : parsed.records) {
        if (record.type == "IFCRELVOIDSELEMENT" && !reconstructed_relations.contains(record.id))
            add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                           "relationship_not_reconstructed");
    }
    std::map<int, std::vector<std::pair<int, int>>> fills;
    std::map<int, std::size_t> fill_use;
    for (const auto& record : parsed.records) {
        if (record.type != "IFCRELFILLSELEMENT") continue;
        const auto fields = split_top_level(record.args, argument_count, limits);
        require(fields.size() == 6);
        const auto void_id = reference(fields[4]), fill_id = reference(fields[5]);
        require(void_id && fill_id && find_record(parsed, *void_id) && find_record(parsed, *fill_id));
        require(find_record(parsed, *void_id)->type == "IFCOPENINGELEMENT" &&
            (find_record(parsed, *fill_id)->type == "IFCDOOR" || find_record(parsed, *fill_id)->type == "IFCWINDOW" ||
             find_record(parsed, *fill_id)->type == "IFCBUILDINGELEMENTPROXY"));
        fills[*void_id].push_back({*fill_id, record.id});
        ++fill_use[*fill_id];
    }
    std::set<int> reconstructed_fills;
    std::set<int> reconstructed_fill_relations;
#ifdef SKETCH_IFC_NATIVE_GEOMETRY
    for (auto& opening : result.entities) {
        if (!supported_units || opening.type != "opening") continue;
        const auto void_id = opening.extensions.at("ifc_source").at("record_id").get<int>();
        const auto links = fills.find(void_id);
        if (links == fills.end() || links->second.size() != 1) continue;
        const auto [fill_id, relation_id] = links->second.front();
        if (fill_use.at(fill_id) != 1 || !metadata_by_id.contains(fill_id) ||
            !metadata_by_id.contains(void_id) || !meshes_by_id.contains(fill_id)) continue;
        const auto& metadata = metadata_by_id.at(fill_id);
        const auto& void_metadata = metadata_by_id.at(void_id);
        try {
            const auto host = std::find_if(result.entities.begin(), result.entities.end(), [&](const auto& candidate) {
                return candidate.id == opening.properties.at("wall_id").get<std::string>() && candidate.type == "wall";
            });
            if (host == result.entities.end() || !native_mesh_role(metadata, "fill") ||
                !metadata.contains("_vertex_ifc_host") || !same_native_host(*host, metadata.at("_vertex_ifc_host")) ||
                metadata.value("wall_id", "") != host->properties.value("ifc_name", "") ||
                void_metadata.value("wall_id", "") != host->properties.value("ifc_name", "") ||
                !same_native_opening(opening, metadata) || !same_native_opening(opening, void_metadata) ||
                !metadata.contains("opening_assembly") || !void_metadata.contains("opening_assembly") ||
                metadata.at("opening_assembly") != void_metadata.at("opening_assembly") ||
                metadata.contains("door_operation") != void_metadata.contains("door_operation") ||
                (metadata.contains("door_operation") && metadata.at("door_operation") != void_metadata.at("door_operation")))
                continue;
            const auto profile = parse_opening_assembly(metadata.at("opening_assembly"));
            Entity candidate = opening; candidate.properties = metadata;
            const auto operation = native_operation(candidate);
            const auto checked_wall = operation && operation->kind == DoorOperationKind::pocket_sliding
                ? native_wall(*host, {&candidate}) : native_wall(*host);
            // Swept-void projections on oblique hosts introduce roundoff in
            // station/sill values. After agreement with that independent void
            // geometry is proven above, regenerate using exact source values;
            // even sub-ULP changes can alter native triangulation ordering.
            const auto checked_opening = native_opening(candidate);
            const bool door = profile.kind == OpeningAssemblyKind::door;
            const bool passage = profile.kind == OpeningAssemblyKind::passage;
            const auto* fill_record = find_record(parsed, fill_id);
            const auto fields = split_top_level(fill_record->args, argument_count, limits);
            const auto frame = product_frame(parsed, fields, argument_count, limits);
            const bool legacy_fixed_window = profile.kind == OpeningAssemblyKind::window &&
                profile.window_layout == WindowLayoutKind::fixed &&
                metadata.at("opening_assembly").value("version", 0) == 1;
            bool product_matches = false;
            if (passage) {
                product_matches = passage_product(fill_record->type, fields, limits);
            } else if (fields.size() == 13) {
                product_matches = (door ? fill_record->type == "IFCDOOR" : fill_record->type == "IFCWINDOW") &&
                    fields[10] == (door ? ".DOOR." : ".WINDOW.") &&
                    (fields[11] == (door ? door_operation_enum(operation) : window_partition_enum(profile)) ||
                     (legacy_fixed_window && fields[11] == ".NOTDEFINED.")) &&
                    fields[12] == (door ? door_operation_label(operation, limits) : window_partition_label(profile, limits)) &&
                    std::abs(number<double>(fields[8]) - opening.properties.at("height_m").get<double>()) <= kTolerance &&
                    frame && std::abs(number<double>(fields[9]) -
                        fill_overall_width(checked_wall, checked_opening, *frame)) <= kTolerance;
            }
            if (!product_matches ||
                metadata.value("opening_kind", "") != opening_assembly_kind_name(profile.kind) ||
                void_metadata.value("opening_kind", "") != opening_assembly_kind_name(profile.kind) ||
                (!door && operation) ||
                !frame || !same_frame(*frame, fill_frame(checked_wall, checked_opening, operation)) ||
                !matching_meshes(meshes_by_id.at(fill_id), ifc_native_fill_mesh(checked_wall,
                    checked_opening, profile, operation, limits.max_mesh_vertices, limits.max_mesh_triangles)))
                continue;
            for (const auto* key : {"offset_m", "width_m", "sill_m", "height_m"})
                opening.properties[key] = metadata.at(key);
            opening.properties["opening_kind"] = opening_assembly_kind_name(profile.kind);
            opening.properties["opening_assembly"] = metadata.at("opening_assembly");
            if (operation) opening.properties["door_operation"] = metadata.at("door_operation");
            opening.extensions["ifc_fill_source"] = {{"record_id", fill_id}, {"record_type", fill_record->type},
                {"arguments", fill_record->args}, {"relationship_id", relation_id}, {"properties", metadata}};
            reconstructed_fills.insert(fill_id);
            reconstructed_fill_relations.insert(relation_id);
            pending_pocket_voids.erase(opening.id);
        } catch (const std::exception&) { }
    }
    // A compound pocket void cannot become a live mouth-only opening when
    // its independent manufactured-fill proof fails. Preserve its original
    // carrier and source evidence until the complete mechanism is admitted.
    for (auto& opening : result.entities) {
        const auto pending = pending_pocket_voids.find(opening.id);
        if (pending == pending_pocket_voids.end()) continue;
        const auto source_id = opening.extensions.at("ifc_source").at("record_id").get<int>();
        opening = std::move(pending->second);
        add_diagnostic(result.diagnostics, "#" + std::to_string(source_id), "IFCOPENINGELEMENT",
            "pocket_cavity_semantics_not_reconstructed");
        for (const auto& [host_id, relation_id] : hosts.at(opening.id)) {
            (void)host_id;
            reconstructed_relations.erase(relation_id);
            add_diagnostic(result.diagnostics, "#" + std::to_string(relation_id), "IFCRELVOIDSELEMENT",
                "relationship_not_reconstructed");
        }
    }
#endif
    std::erase_if(result.entities, [&](const auto& entity) {
        return reconstructed_fills.contains(entity.extensions.at("ifc_source").at("record_id").template get<int>());
    });
    std::erase_if(result.diagnostics, [&](const auto& diagnostic) {
        return std::any_of(reconstructed_fills.begin(), reconstructed_fills.end(), [&](int id) {
            return diagnostic.source_id == "#" + std::to_string(id);
        });
    });
    for (const auto& record : parsed.records)
        if (record.type == "IFCRELFILLSELEMENT" && !reconstructed_fill_relations.contains(record.id))
            add_diagnostic(result.diagnostics, "#" + std::to_string(record.id), record.type,
                "fill_semantics_not_reconstructed");
#ifdef SKETCH_IFC_NATIVE_GEOMETRY
    if (supported_units) reconstruct_corner_windows(parsed,metadata_by_id,meshes_by_id,roof_relations,
        aggregate_parents,native_ledger,argument_count,limits,result);
    if (supported_units) reconstruct_independent_assemblies(parsed,metadata_by_id,meshes_by_id,roof_relations,
        aggregate_parents,native_ledger,argument_count,limits,result);
    // Reserve the existing candidates' cost first, then admit native additions
    // against one file-wide budget. A declined native carrier stays retained;
    // it cannot make an otherwise usable worker response exceed admission cost.
    project_import_detail::GeometryBudget candidate_budget;
    for (const auto& entity : result.entities) {
        if (entity.type != "slab" && entity.type != "boundary") continue;
        // Reserve analytical work by count, without changing admission of
        // existing conservative generic projections (for example an unbound
        // retraced opening). The isolated-response validator still checks all
        // geometry before transport; native roof/room admission remains strict.
        auto topology_segments = entity.properties.at("boundary").size();
        candidate_budget.charge(topology_segments);
        if (entity.type == "slab") {
            for (const auto& hole : entity.properties.at("holes")) {
                candidate_budget.charge(hole.size());
                topology_segments += hole.size();
            }
            candidate_budget.charge_cross(topology_segments);
        }
    }
    for (const bool rail_pass : {false,true}) for (auto& entity : result.entities) {
        if (rail_pass ? entity.type != "railing" : entity.type != "roof" && entity.type != "room" && entity.type != "stair") continue;
        auto proposed = candidate_budget;
        try {
            if (entity.type == "roof") project_import_detail::validate_roof(entity, proposed);
            else if (entity.type == "room") project_import_detail::validate_room(entity, proposed);
            else {
                const Entity* host = nullptr;
                if (entity.type == "railing" && entity.properties.contains("host")) {
                    const auto host_id = entity.properties.at("host").at("stair_id").get<std::string>();
                    const auto found = std::find_if(result.entities.begin(),result.entities.end(),
                        [&](const auto& e){return e.id == host_id && e.type == "stair";});
                    require(found != result.entities.end()); host = &*found;
                }
                proposed.charge(stair_railing_work(entity,host));
            }
            candidate_budget = proposed;
        } catch (const std::exception&) {
            const auto source = entity.extensions.at("ifc_source");
            const auto metadata = entity.extensions.at("ifc_vertex_properties");
            const auto record_id = source.at("record_id").get<int>();
            const auto kind = source.at("record_type").get<std::string>();
            entity.type = "ifc_reference";
            entity.properties = {{"ifc_name",entity.id},{"ifc_type",kind}};
            entity.extensions = {{"ifc_source",source},{"ifc_vertex_properties",metadata}};
            add_diagnostic(result.diagnostics, "#" + std::to_string(record_id), kind,
                (kind == "IFCSTAIR" || kind == "IFCRAILING") ?
                    "native_stair_or_railing_candidate_budget_exceeded" : "native_roof_or_room_candidate_budget_exceeded");
        }
    }
    try {
        if (!Document::create(project_import_detail::detached_ifc_validation_entities(result.entities)).snapshot().is_editable())
            throw std::invalid_argument("ifc_native_detached_graph_inconsistent");
    } catch (const std::exception&) {
        // A cross-product child/host collision must not escape as an active
        // native graph. Preserve every implicated native carrier as source.
        for (auto& entity : result.entities) if (entity.type == "stair" || entity.type == "railing" ||
            entity.type == "corner_window" || (entity.type == "opening" && entity.properties.contains("corner_window_id")) ||
            (entity.type == "roof" && roof_has_skylights(entity.properties))) {
            const auto source = entity.extensions.at("ifc_source");
            const auto metadata = entity.extensions.at("ifc_vertex_properties");
            const bool roof = entity.type == "roof";
            const bool corner = entity.type == "corner_window" || entity.properties.contains("corner_window_id");
            entity.type = "ifc_reference";
            entity.properties = {{"ifc_name",entity.id},{"ifc_type",source.at("record_type")}};
            entity.extensions = {{"ifc_source",source},{"ifc_vertex_properties",metadata}};
            add_diagnostic(result.diagnostics,"#"+std::to_string(source.at("record_id").get<int>()),
                source.at("record_type").get<std::string>(), corner ? "native_corner_detached_graph_inconsistent" : roof ?
                    "native_roof_detached_graph_inconsistent" : "native_stair_or_railing_detached_graph_inconsistent");
        }
    }
    std::set<int> consumed_roof_children;
    for (const auto& roof : result.entities) {
        if (roof.type != "roof") continue;
        const auto record_id = roof.extensions.at("ifc_source").at("record_id").get<int>();
        if (admitted_roof_children.contains(record_id)) {
            const auto& children = admitted_roof_children.at(record_id);
            consumed_roof_children.insert(children.begin(),children.end());
        }
    }
    std::erase_if(result.entities, [&](const Entity& entity) {
        return consumed_roof_children.contains(entity.extensions.at("ifc_source").at("record_id").get<int>());
    });
    std::erase_if(result.diagnostics, [&](const IfcProjectDiagnostic& diagnostic) {
        return std::any_of(consumed_roof_children.begin(),consumed_roof_children.end(),[&](int id) {
            return diagnostic.source_id == "#" + std::to_string(id);
        });
    });
#endif
    result.source_retention_required = !result.diagnostics.empty();
    return result;
}

} // namespace sketch
