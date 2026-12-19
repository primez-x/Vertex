#include "bulk_presentation_dialog.hpp"

#include "sketch/annotation_entity_codec.hpp"
#include "sketch/building_entity.hpp"

#include <QCheckBox>
#include <QColor>
#include <QColorDialog>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QPixmap>
#include <QPushButton>
#include <QRegularExpression>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace sketch::desktop {
namespace {

using json = nlohmann::json;

bool is_area_type(std::string_view type) {
    return type == "boundary" || type == "measurement_boundary" || type == "room_boundary";
}

bool is_object_type(std::string_view type) {
    return type == "wall" || type == "opening" || type == "slab" || type == "room" ||
           type == "assembly_instance" || type == "roof_join" ||
           can_recognize_building_entity_type(type);
}

struct LabelTarget {
    std::string owner_id;
    std::string label_id;
};

struct ColorRow {
    QCheckBox* enabled{};
    QLineEdit* hex{};
};

ColorRow add_color_row(QFormLayout* form, QWidget* parent, const QString& label,
                       const QString& object_name, const QString& initial_hex) {
    auto* check = new QCheckBox(label, parent);
    check->setObjectName(object_name + QStringLiteral("Enabled"));
    auto* container = new QWidget(parent);
    auto* row = new QHBoxLayout(container);
    row->setContentsMargins(0, 0, 0, 0);
    auto* edit = new QLineEdit(initial_hex, container);
    edit->setObjectName(object_name);
    edit->setPlaceholderText(QStringLiteral("#RRGGBB"));
    auto* pick = new QPushButton(QStringLiteral("Choose…"), container);
    pick->setAccessibleName(QStringLiteral("Choose %1").arg(label.toLower()));
    const auto refresh_swatch = [edit, pick] {
        const QColor color(edit->text().trimmed());
        QPixmap swatch(14, 14);
        swatch.fill(color.isValid() ? color : Qt::transparent);
        pick->setIcon(QIcon(swatch));
    };
    QObject::connect(edit, &QLineEdit::textChanged, parent, refresh_swatch);
    QObject::connect(pick, &QPushButton::clicked, parent, [parent, edit, label] {
        const QColor current(edit->text().trimmed());
        const QColor chosen = QColorDialog::getColor(
            current.isValid() ? current : QColor(Qt::gray), parent, label);
        if (chosen.isValid()) edit->setText(chosen.name(QColor::HexRgb));
    });
    refresh_swatch();
    row->addWidget(edit, 1);
    row->addWidget(pick);
    container->setEnabled(false);
    QObject::connect(check, &QCheckBox::toggled, container, &QWidget::setEnabled);
    form->addRow(check, container);
    return {check, edit};
}

} // namespace

std::optional<ApplyEntityChanges> run_bulk_presentation_dialog(
    const DocumentSnapshot& source,
    const QStringList& selected_ids,
    const std::map<std::string, PresentationOverride, std::less<>>& object_defaults,
    const std::vector<SymbolDefinition>& symbol_catalog,
    const std::function<std::string(std::string_view)>& allocate_id,
    QWidget* parent) {
    std::vector<std::pair<std::string, std::string>> override_targets;
    std::vector<LabelTarget> label_targets;
    std::map<std::string, std::string, std::less<>> label_owners;
    std::optional<std::string> primary_annotation_id;

    for (const auto& [id, entity] : source.entities()) {
        if (entity.type != kAnnotationEntityType) continue;
        if (!primary_annotation_id) primary_annotation_id = id;
        const auto state = decode_annotation_entity(entity);
        for (const auto& label : state.labels) {
            label_owners[label.id] = id;
        }
    }

    std::set<std::string, std::less<>> seen_ids;
    for (const auto& qid : selected_ids) {
        const std::string id = qid.toStdString();
        if (!seen_ids.insert(id).second) continue;
        if (const auto entity_it = source.entities().find(id); entity_it != source.entities().end()) {
            const auto& type = entity_it->second.type;
            if (is_area_type(type)) {
                override_targets.emplace_back("area", id);
            } else if (is_object_type(type)) {
                override_targets.emplace_back("object", id);
            }
            continue;
        }
        if (const auto label_it = label_owners.find(id); label_it != label_owners.end()) {
            label_targets.push_back({label_it->second, id});
        }
    }

    if (override_targets.empty() && label_targets.empty()) {
        throw std::invalid_argument(
            "Select at least one area, wall, building object, or label to edit drawing appearance.");
    }

    QDialog dialog(parent);
    if (parent && parent->testAttribute(Qt::WA_DontShowOnScreen)) {
        dialog.setAttribute(Qt::WA_DontShowOnScreen);
    }
    dialog.setObjectName(QStringLiteral("bulkPresentationDialog"));
    dialog.setWindowTitle(QStringLiteral("Drawing appearance for selection"));
    dialog.setMinimumWidth(420);

    auto* layout = new QVBoxLayout(&dialog);
    auto* summary = new QLabel(
        QStringLiteral("Applies only checked properties to %1 selected item(s) in one undo step. "
                       "Unchecked properties keep existing values.")
            .arg(static_cast<int>(override_targets.size() + label_targets.size())),
        &dialog);
    summary->setWordWrap(true);
    layout->addWidget(summary);

    ColorRow outline_color{};
    QCheckBox* line_width_enabled{};
    QDoubleSpinBox* line_width{};
    QCheckBox* line_pattern_enabled{};
    QComboBox* line_pattern{};
    ColorRow fill_color{};
    QCheckBox* fill_pattern_enabled{};
    QComboBox* fill_pattern{};
    QCheckBox* fill_opacity_enabled{};
    QDoubleSpinBox* fill_opacity{};

    if (!override_targets.empty()) {
        auto* stroke_group = new QGroupBox(QStringLiteral("Lines and fills"), &dialog);
        auto* form = new QFormLayout(stroke_group);
        outline_color = add_color_row(form, stroke_group, QStringLiteral("Outline color"),
                                      QStringLiteral("bulkOutlineColor"), QStringLiteral("#1f2937"));

        line_width_enabled = new QCheckBox(QStringLiteral("Line width"), stroke_group);
        line_width_enabled->setObjectName(QStringLiteral("bulkLineWidthEnabled"));
        line_width = new QDoubleSpinBox(stroke_group);
        line_width->setObjectName(QStringLiteral("bulkLineWidthMm"));
        line_width->setRange(0.05, 10.0);
        line_width->setDecimals(2);
        line_width->setSingleStep(0.05);
        line_width->setSuffix(QStringLiteral(" mm"));
        line_width->setValue(0.35);
        line_width->setEnabled(false);
        QObject::connect(line_width_enabled, &QCheckBox::toggled, line_width, &QWidget::setEnabled);
        form->addRow(line_width_enabled, line_width);

        line_pattern_enabled = new QCheckBox(QStringLiteral("Line pattern"), stroke_group);
        line_pattern_enabled->setObjectName(QStringLiteral("bulkLinePatternEnabled"));
        line_pattern = new QComboBox(stroke_group);
        line_pattern->setObjectName(QStringLiteral("bulkLinePattern"));
        for (const auto* pat : {"solid", "dash", "dot", "dashdot"}) {
            line_pattern->addItem(QString::fromLatin1(pat), QString::fromLatin1(pat));
        }
        line_pattern->setEnabled(false);
        QObject::connect(line_pattern_enabled, &QCheckBox::toggled, line_pattern, &QWidget::setEnabled);
        form->addRow(line_pattern_enabled, line_pattern);

        fill_color = add_color_row(form, stroke_group, QStringLiteral("Fill color"),
                                   QStringLiteral("bulkFillColor"), QStringLiteral("#e2e8f0"));

        fill_pattern_enabled = new QCheckBox(QStringLiteral("Fill pattern"), stroke_group);
        fill_pattern_enabled->setObjectName(QStringLiteral("bulkFillPatternEnabled"));
        fill_pattern = new QComboBox(stroke_group);
        fill_pattern->setObjectName(QStringLiteral("bulkFillPattern"));
        fill_pattern->addItem(QStringLiteral("None"), QStringLiteral("none"));
        fill_pattern->addItem(QStringLiteral("Solid"), QStringLiteral("solid"));
        fill_pattern->addItem(QStringLiteral("Hatch"), QStringLiteral("hatch"));
        fill_pattern->addItem(QStringLiteral("Cross"), QStringLiteral("cross"));
        fill_pattern->addItem(QStringLiteral("Horizontal"), QStringLiteral("horizontal"));
        fill_pattern->addItem(QStringLiteral("Dots"), QStringLiteral("dots"));
        fill_pattern->setEnabled(false);
        QObject::connect(fill_pattern_enabled, &QCheckBox::toggled, fill_pattern, &QWidget::setEnabled);
        form->addRow(fill_pattern_enabled, fill_pattern);

        fill_opacity_enabled = new QCheckBox(QStringLiteral("Fill opacity"), stroke_group);
        fill_opacity_enabled->setObjectName(QStringLiteral("bulkFillOpacityEnabled"));
        fill_opacity = new QDoubleSpinBox(stroke_group);
        fill_opacity->setObjectName(QStringLiteral("bulkFillOpacity"));
        fill_opacity->setRange(0.0, 100.0);
        fill_opacity->setDecimals(1);
        fill_opacity->setSuffix(QStringLiteral(" %"));
        fill_opacity->setValue(20.0);
        fill_opacity->setEnabled(false);
        QObject::connect(fill_opacity_enabled, &QCheckBox::toggled, fill_opacity, &QWidget::setEnabled);
        form->addRow(fill_opacity_enabled, fill_opacity);

        layout->addWidget(stroke_group);
    }

    ColorRow text_color{};
    QCheckBox* text_size_enabled{};
    QDoubleSpinBox* text_size_mm{};
    QComboBox* text_bold{};
    QComboBox* text_italic{};

    if (!label_targets.empty()) {
        auto* text_group = new QGroupBox(QStringLiteral("Text labels"), &dialog);
        auto* form = new QFormLayout(text_group);
        text_color = add_color_row(form, text_group, QStringLiteral("Text color"),
                                   QStringLiteral("bulkTextColor"), QStringLiteral("#0f172a"));

        text_size_enabled = new QCheckBox(QStringLiteral("Text height"), text_group);
        text_size_enabled->setObjectName(QStringLiteral("bulkTextSizeEnabled"));
        text_size_mm = new QDoubleSpinBox(text_group);
        text_size_mm->setObjectName(QStringLiteral("bulkTextSizeMm"));
        text_size_mm->setRange(0.05, 5.0);
        text_size_mm->setDecimals(2);
        text_size_mm->setSingleStep(0.05);
        text_size_mm->setSuffix(QStringLiteral(" m"));
        text_size_mm->setValue(0.18);
        text_size_mm->setEnabled(false);
        QObject::connect(text_size_enabled, &QCheckBox::toggled, text_size_mm, &QWidget::setEnabled);
        form->addRow(text_size_enabled, text_size_mm);

        text_bold = new QComboBox(text_group);
        text_bold->setObjectName(QStringLiteral("bulkTextBold"));
        text_bold->addItems({QStringLiteral("Keep current"), QStringLiteral("Bold"), QStringLiteral("Regular")});
        form->addRow(QStringLiteral("Weight"), text_bold);

        text_italic = new QComboBox(text_group);
        text_italic->setObjectName(QStringLiteral("bulkTextItalic"));
        text_italic->addItems({QStringLiteral("Keep current"), QStringLiteral("Italic"), QStringLiteral("Upright")});
        form->addRow(QStringLiteral("Style"), text_italic);

        layout->addWidget(text_group);
    }

    auto* error_label = new QLabel(&dialog);
    error_label->setObjectName(QStringLiteral("bulkPresentationError"));
    error_label->setWordWrap(true);
    error_label->setStyleSheet(QStringLiteral("color:#b42318;"));
    layout->addWidget(error_label);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Apply | QDialogButtonBox::Cancel, &dialog);
    layout->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    std::optional<ApplyEntityChanges> result;
    QObject::connect(buttons->button(QDialogButtonBox::Apply), &QPushButton::clicked, &dialog, [&] {
        try {
            static const QRegularExpression hex_re(QStringLiteral("^#[0-9A-Fa-f]{6}$"));
            const auto validate_hex = [&](const ColorRow& row, const char* name) {
                if (row.enabled && row.enabled->isChecked() &&
                    !hex_re.match(row.hex->text().trimmed()).hasMatch()) {
                    throw std::invalid_argument(std::string(name) + " must use #RRGGBB format.");
                }
            };
            validate_hex(outline_color, "Outline color");
            validate_hex(fill_color, "Fill color");
            validate_hex(text_color, "Text color");

            const bool any_override_edit = !override_targets.empty() &&
                ((outline_color.enabled && outline_color.enabled->isChecked()) ||
                 (line_width_enabled && line_width_enabled->isChecked()) ||
                 (line_pattern_enabled && line_pattern_enabled->isChecked()) ||
                 (fill_color.enabled && fill_color.enabled->isChecked()) ||
                 (fill_pattern_enabled && fill_pattern_enabled->isChecked()) ||
                 (fill_opacity_enabled && fill_opacity_enabled->isChecked()));
            const bool any_label_edit = !label_targets.empty() &&
                ((text_color.enabled && text_color.enabled->isChecked()) ||
                 (text_size_enabled && text_size_enabled->isChecked()) ||
                 (text_bold && text_bold->currentIndex() != 0) ||
                 (text_italic && text_italic->currentIndex() != 0));

            if (!any_override_edit && !any_label_edit) {
                dialog.accept();
                return;
            }

            std::map<std::string, AnnotationState, std::less<>> modified_states;
            std::map<std::string, Entity, std::less<>> modified_owners;
            const auto get_state = [&](const std::string& owner_id) -> AnnotationState& {
                auto [it, inserted] = modified_states.try_emplace(owner_id);
                if (inserted) {
                    if (const auto existing = source.entities().find(owner_id);
                        existing != source.entities().end()) {
                        modified_owners.emplace(owner_id, existing->second);
                        it->second = decode_annotation_entity(existing->second);
                    } else {
                        modified_owners.emplace(owner_id,
                                                make_annotation_entity(owner_id, AnnotationState{}));
                    }
                }
                return it->second;
            };

            if (any_override_edit) {
                std::string default_owner_id;
                if (primary_annotation_id) {
                    default_owner_id = *primary_annotation_id;
                } else {
                    do {
                        default_owner_id = allocate_id("annotations");
                    } while (source.entities().contains(default_owner_id));
                }

                for (const auto& [target_kind, target_id] : override_targets) {
                    std::string owner_id = default_owner_id;
                    for (const auto& [ann_id, ann_entity] : source.entities()) {
                        if (ann_entity.type != kAnnotationEntityType) continue;
                        const auto state = decode_annotation_entity(ann_entity);
                        if (std::any_of(state.overrides.begin(), state.overrides.end(),
                                        [&](const PresentationOverride& item) {
                                            return item.target_kind == target_kind && item.target_id == target_id;
                                        })) {
                            owner_id = ann_id;
                            break;
                        }
                    }

                    AnnotationState& state = get_state(owner_id);
                    auto existing_it = std::find_if(state.overrides.begin(), state.overrides.end(),
                                                    [&](const PresentationOverride& item) {
                                                        return item.target_kind == target_kind &&
                                                               item.target_id == target_id;
                                                    });

                    PresentationOverride value;
                    if (existing_it != state.overrides.end() && !existing_it->inherit_appearance) {
                        value = *existing_it;
                    } else {
                        if (existing_it != state.overrides.end()) {
                            value = *existing_it;
                        }
                        if (const auto def_it = object_defaults.find(target_id);
                            def_it != object_defaults.end()) {
                            value.style.stroke_color = def_it->second.style.stroke_color;
                            value.style.fill_color = def_it->second.style.fill_color;
                            value.style.fill_pattern = def_it->second.style.fill_pattern;
                            value.style.fill_opacity = def_it->second.style.fill_opacity;
                            value.style.line_pattern = def_it->second.style.line_pattern;
                            value.style.stroke_width_metres = def_it->second.style.stroke_width_metres;
                            value.paper_line_width_mm = def_it->second.paper_line_width_mm;
                        } else {
                            value.style.stroke_color = "#1f2937";
                            value.style.fill_color = "#e2e8f0";
                            value.style.fill_pattern = "none";
                            value.paper_line_width_mm = 0.34;
                        }
                        value.target_kind = target_kind;
                        value.target_id = target_id;
                    }
                    value.inherit_appearance = false;

                    if (outline_color.enabled->isChecked()) {
                        value.style.stroke_color = outline_color.hex->text().trimmed().toStdString();
                    }
                    if (line_width_enabled->isChecked()) {
                        value.paper_line_width_mm = line_width->value();
                        value.style.stroke_width_metres = line_width->value() / 1000.0;
                    }
                    if (line_pattern_enabled->isChecked()) {
                        value.style.line_pattern = line_pattern->currentData().toString().toStdString();
                    }
                    if (fill_color.enabled->isChecked()) {
                        value.style.fill_color = fill_color.hex->text().trimmed().toStdString();
                    }
                    if (fill_pattern_enabled->isChecked()) {
                        value.style.fill_pattern = fill_pattern->currentData().toString().toStdString();
                    }
                    if (fill_opacity_enabled->isChecked()) {
                        value.style.fill_opacity = fill_opacity->value() / 100.0;
                    }

                    if (existing_it != state.overrides.end()) {
                        *existing_it = std::move(value);
                    } else {
                        state.overrides.push_back(std::move(value));
                    }
                }
            }

            if (any_label_edit) {
                for (const auto& target : label_targets) {
                    AnnotationState& state = get_state(target.owner_id);
                    for (auto& label : state.labels) {
                        if (label.id != target.label_id) continue;
                        if (text_color.enabled->isChecked()) {
                            label.style.stroke_color = text_color.hex->text().trimmed().toStdString();
                        }
                        if (text_size_enabled->isChecked()) {
                            label.style.text_height_metres = text_size_mm->value();
                        }
                        if (text_bold->currentIndex() == 1) {
                            label.style.bold = true;
                        } else if (text_bold->currentIndex() == 2) {
                            label.style.bold = false;
                        }
                        if (text_italic->currentIndex() == 1) {
                            label.style.italic = true;
                        } else if (text_italic->currentIndex() == 2) {
                            label.style.italic = false;
                        }
                    }
                }
            }

            ApplyEntityChanges command{source.revision(), {}, {}, "Edit appearance for selection"};
            for (auto& [id, state] : modified_states) {
                Entity& updated = modified_owners.at(id);
                updated.properties["state"] = encode_annotation_state(state, symbol_catalog);
                validate_annotation_entity(updated);
                const auto original = source.entities().find(id);
                if (original == source.entities().end() || original->second != updated) {
                    command.entity_changes.push_back(EntityChange::upsert(std::move(updated)));
                }
            }
            if (!command.entity_changes.empty()) {
                result = std::move(command);
            }
            dialog.accept();
        } catch (const std::exception& error) {
            error_label->setText(QString::fromUtf8(error.what()));
        }
    });

    if (dialog.exec() != QDialog::Accepted) return std::nullopt;
    return result;
}

} // namespace sketch::desktop
