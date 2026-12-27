#include "main_window.hpp"

#ifdef ARCHSTREAMER_HAS_HOST
#include "add_games_dialog.hpp"
#include "common/game_identity.hpp"
#include "convert_discs_dialog.hpp"
#include "host/catalog/catalog_ops.hpp"
#include "host/catalog/game_meta_edit_log.hpp"
#include "host/catalog/game_meta_store.hpp"
#include "host/catalog/save_manager.hpp"
#include "steam_rom_manager.hpp"
#endif

#include <QAbstractItemView>
#include <QBrush>
#include <QCheckBox>
#include <QColor>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTabWidget>
#include <QVBoxLayout>
#include <QWidget>
#include <QWidgetAction>

#include <optional>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>

namespace archstreamer::gui {

#ifdef ARCHSTREAMER_HAS_HOST

namespace {

QString qstr(const std::string& value) {
    return QString::fromStdString(value);
}

void setup_flat_table(QTableWidget* table) {
    table->setAlternatingRowColors(true);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSortingEnabled(true);
    table->setWordWrap(false);
    table->verticalHeader()->setVisible(false);
    table->horizontalHeader()->setSectionsMovable(true);
    table->horizontalHeader()->setStretchLastSection(true);
    table->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
}

bool row_matches_filter(const QStringList& cells, const QString& filter) {
    if (filter.isEmpty()) {
        return true;
    }
    return cells.join(QLatin1Char('\n')).toLower().contains(filter);
}

QTableWidgetItem* cell(const QString& text) {
    auto* item = new QTableWidgetItem(text);
    item->setToolTip(text);
    return item;
}

QString format_epoch_local(std::int64_t epoch_secs) {
    // Reasonable unix-second band (2001-03 … 2100). Outside this, values are
    // legacy file-clock stamps and are not calendar times.
    if (epoch_secs < 1'000'000'000LL || epoch_secs > 4'102'444'800LL) {
        return QStringLiteral("—");
    }
    const auto dt = QDateTime::fromSecsSinceEpoch(epoch_secs);
    if (!dt.isValid()) {
        return QStringLiteral("—");
    }
    return dt.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
}

QTableWidgetItem* epoch_cell(std::int64_t epoch_secs) {
    auto* item = cell(format_epoch_local(epoch_secs));
    item->setData(Qt::UserRole, static_cast<qint64>(epoch_secs));
    if (epoch_secs > 0) {
        item->setToolTip(QStringLiteral("%1\nunix: %2").arg(item->text()).arg(epoch_secs));
    }
    return item;
}

CatalogFsOptions catalog_fs_from_window(const MainWindow* window, bool apply_filesystem) {
    CatalogFsOptions fs;
    fs.apply_filesystem = apply_filesystem;
    if (window != nullptr) {
        fs.save_root = window->save_root_path();
        fs.art_root = window->art_root_path();
        fs.rom_root = window->rom_root_path();
        fs.dlc_root = window->dlc_root_path();
    }
    return fs;
}

void show_op_result(QWidget* parent, const CatalogOpResult& result) {
    QString detail = qstr(result.message);
    if (result.edit_id > 0) {
        detail += QStringLiteral("\nedit_id: %1").arg(result.edit_id);
    }
    if (!result.effects.empty()) {
        detail += QStringLiteral("\n\n");
        for (const auto& line : result.effects) {
            detail += QStringLiteral("• ") + qstr(line) + QStringLiteral("\n");
        }
    }
    if (!result.old_game_id.empty() || !result.new_game_id.empty()) {
        detail += QStringLiteral("\n");
        if (!result.old_game_id.empty()) {
            detail += QStringLiteral("old game_id: ") + qstr(result.old_game_id) + QStringLiteral("\n");
        }
        if (!result.new_game_id.empty() && result.new_game_id != result.old_game_id) {
            detail += QStringLiteral("new game_id: ") + qstr(result.new_game_id) + QStringLiteral("\n");
        }
    }
    if (result.ok) {
        QMessageBox::information(parent, "Catalog op", detail);
    } else {
        QMessageBox::warning(parent, "Catalog op failed", detail);
    }
}

std::optional<std::int64_t> selected_edit_id(QTableWidget* table) {
    if (table == nullptr) {
        return std::nullopt;
    }
    const auto rows = table->selectionModel()->selectedRows();
    if (rows.isEmpty()) {
        return std::nullopt;
    }
    const auto* item = table->item(rows.front().row(), 0);
    if (item == nullptr) {
        return std::nullopt;
    }
    bool ok = false;
    const auto id = item->text().toLongLong(&ok);
    if (!ok) {
        return std::nullopt;
    }
    return id;
}

int selected_table_row(QTableWidget* table) {
    if (table == nullptr || table->selectionModel() == nullptr) {
        return -1;
    }
    const auto rows = table->selectionModel()->selectedRows();
    if (!rows.isEmpty()) {
        return rows.front().row();
    }
    const auto indexes = table->selectionModel()->selectedIndexes();
    if (!indexes.isEmpty()) {
        return indexes.front().row();
    }
    return -1;
}

std::optional<std::string> selected_play_modes_game_id(QTableWidget* table) {
    const int row = selected_table_row(table);
    if (row < 0) {
        return std::nullopt;
    }
    // game_id is the last column (system, display_name, version lead the row).
    const auto* item = table->item(row, table->columnCount() - 1);
    if (item == nullptr || item->text().isEmpty()) {
        return std::nullopt;
    }
    return item->text().toStdString();
}

bool same_editable_identity(const GameMetaRecord& left, const GameMetaRecord& right) {
    return left.system_key == right.system_key && left.system_name == right.system_name
        && left.display_name == right.display_name && left.canonical_name == right.canonical_name
        && left.core_name == right.core_name && left.version == right.version
        && left.language == right.language && left.region == right.region
        && left.source == right.source;
}

bool same_play_modes(const GamePlayModesRecord& left, const GamePlayModesRecord& right) {
    return left.supports_singleplayer == right.supports_singleplayer
        && left.supports_multiplayer == right.supports_multiplayer
        && left.min_players == right.min_players && left.max_players == right.max_players
        && left.source == right.source;
}

std::optional<GameMetaRecord> selected_meta_row(QTableWidget* table) {
    const int row = selected_table_row(table);
    if (row < 0) {
        return std::nullopt;
    }
    auto text = [&](int col) {
        const auto* item = table->item(row, col);
        return item != nullptr ? item->text().toStdString() : std::string{};
    };
    // Column order matches catalog_meta_table_ headers
    // (…, created_at, updated_at, source, content_path, asset_key, identity_key, game_id).
    GameMetaRecord rec;
    rec.system_key = text(0);
    rec.system_name = text(1);
    rec.display_name = text(2);
    rec.version = text(3);
    rec.canonical_name = text(4);
    rec.core_name = text(5);
    rec.language = text(6);
    rec.region = text(7);
    rec.content_stem = text(8);
    {
        const auto* created_item = table->item(row, 9);
        if (created_item != nullptr) {
            const auto role = created_item->data(Qt::UserRole);
            rec.created_at =
                role.isValid() ? role.toLongLong() : created_item->text().toLongLong();
        }
        const auto* updated_item = table->item(row, 10);
        if (updated_item != nullptr) {
            const auto role = updated_item->data(Qt::UserRole);
            rec.updated_at =
                role.isValid() ? role.toLongLong() : updated_item->text().toLongLong();
        }
    }
    rec.source = text(11);
    rec.content_path = text(12);
    rec.asset_key = text(13);
    rec.identity_key = text(14);
    rec.game_id = text(15);
    if (rec.game_id.empty()) {
        return std::nullopt;
    }
    return rec;
}

bool edit_game_meta_dialog(
    QWidget* parent,
    GameMetaRecord& row,
    GamePlayModesRecord& modes,
    bool* apply_fs) {
    QDialog dialog(parent);
    dialog.setWindowTitle("Edit game_meta");
    dialog.resize(560, 720);
    auto* form = new QFormLayout(&dialog);

    auto* system_key = new QLineEdit(qstr(row.system_key), &dialog);
    auto* system_name = new QLineEdit(qstr(row.system_name), &dialog);
    auto* display_name = new QLineEdit(qstr(row.display_name), &dialog);
    auto* canonical_name = new QLineEdit(qstr(row.canonical_name), &dialog);
    auto* core_name = new QLineEdit(qstr(row.core_name), &dialog);
    auto* version = new QLineEdit(qstr(row.version), &dialog);
    auto* language = new QLineEdit(qstr(row.language), &dialog);
    auto* region = new QLineEdit(qstr(row.region), &dialog);
    auto* content_stem = new QLineEdit(qstr(row.content_stem), &dialog);
    content_stem->setReadOnly(true);
    content_stem->setFocusPolicy(Qt::NoFocus);
    auto* source = new QLineEdit(qstr(row.source), &dialog);
    auto* preview = new QLabel(&dialog);
    preview->setWordWrap(true);
    preview->setTextInteractionFlags(Qt::TextSelectableByMouse);

    auto refresh_preview = [&] {
        GameMetaRecord draft = row;
        draft.system_key = system_key->text().toStdString();
        draft.system_name = system_name->text().toStdString();
        draft.display_name = display_name->text().toStdString();
        draft.canonical_name = canonical_name->text().toStdString();
        draft.core_name = core_name->text().toStdString();
        draft.version = version->text().toStdString();
        draft.language = language->text().toStdString();
        draft.region = region->text().toStdString();
        draft.source = source->text().toStdString();
        draft = recompute_game_meta_identity(std::move(draft));
        content_stem->setText(qstr(draft.content_stem));
        preview->setText(
            QStringLiteral(
                "Derived (not editable):\n"
                "content_stem=%1\n"
                "identity_key=\n%2\n\n"
                "game_id=%3\n"
                "asset_key=%4")
                .arg(
                    qstr(draft.content_stem),
                    qstr(draft.identity_key),
                    qstr(draft.game_id),
                    qstr(draft.asset_key)));
    };

    for (auto* edit : {system_key,
                       system_name,
                       display_name,
                       canonical_name,
                       core_name,
                       version,
                       language,
                       region,
                       source}) {
        QObject::connect(edit, &QLineEdit::textChanged, &dialog, refresh_preview);
    }

    form->addRow("system_key", system_key);
    form->addRow("system_name", system_name);
    form->addRow("display_name", display_name);
    form->addRow("canonical_name", canonical_name);
    form->addRow("core_name", core_name);
    form->addRow("version", version);
    form->addRow("language", language);
    form->addRow("region", region);
    auto* single = new QCheckBox("supports singleplayer", &dialog);
    single->setChecked(modes.supports_singleplayer);
    auto* multi = new QCheckBox("supports multiplayer", &dialog);
    multi->setChecked(modes.supports_multiplayer);
    auto* min_players = new QSpinBox(&dialog);
    auto* max_players = new QSpinBox(&dialog);
    min_players->setRange(0, 255);
    max_players->setRange(0, 255);
    min_players->setValue(modes.min_players);
    max_players->setValue(modes.max_players);
    auto* modes_source = new QLineEdit(qstr(modes.source), &dialog);

    form->addRow("content_stem (derived)", content_stem);
    form->addRow("source", source);
    form->addRow("single", single);
    form->addRow("multi", multi);
    form->addRow("min_players", min_players);
    form->addRow("max_players", max_players);
    form->addRow("play_modes source", modes_source);
    form->addRow("Preview", preview);

    auto* fs_check = new QCheckBox(
        "Also rename on-disk ROM (+ Meta sidecar), saves (content_stem), "
        "Art/<asset_key>/, and DLC/<System>/<game_id>/ when those change",
        &dialog);
    fs_check->setChecked(true);
    form->addRow("", fs_check);

    auto* note = new QLabel(
        "identity_key is composed from system_key + canonical_name + version + "
        "language + region; game_id is sha256(identity_key). "
        "content_stem / asset_key are derived (ROM edge stem, lowercased for saves). "
        "If game_id changes, the old row is removed and the old id is kept as a catalog_id alias.",
        &dialog);
    note->setWordWrap(true);
    form->addRow(note);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    form->addRow(buttons);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        if (max_players->value() < min_players->value()) {
            QMessageBox::warning(
                &dialog, "Edit game", "max_players must be at least min_players.");
            return;
        }
        dialog.accept();
    });
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    refresh_preview();

    if (dialog.exec() != QDialog::Accepted) {
        return false;
    }
    row.system_key = system_key->text().toStdString();
    row.system_name = system_name->text().toStdString();
    row.display_name = display_name->text().toStdString();
    row.canonical_name = canonical_name->text().toStdString();
    row.core_name = core_name->text().toStdString();
    row.version = version->text().toStdString();
    row.language = language->text().toStdString();
    row.region = region->text().toStdString();
    row.source = source->text().toStdString();
    modes.supports_singleplayer = single->isChecked();
    modes.supports_multiplayer = multi->isChecked();
    modes.min_players = static_cast<std::uint8_t>(min_players->value());
    modes.max_players = static_cast<std::uint8_t>(max_players->value());
    modes.source = modes_source->text().toStdString();
    // content_stem is derived in apply_game_meta_edit / recompute_game_meta_identity.
    if (apply_fs != nullptr) {
        *apply_fs = fs_check->isChecked();
    }
    return true;
}

} // namespace

QWidget* MainWindow::build_catalog_tab() {
    auto* page = new QWidget(this);
    auto* root = new QVBoxLayout(page);

    auto* intro = new QLabel(
        "Flat 1:1 view of the local game_meta SQLite tables (identity, aliases, "
        "user_games, play_modes from Meta JSON, and edits history). Use the ops "
        "below to edit identity fields; game_id/asset_key are recomputed. "
        "Filesystem renames are optional.",
        page);
    intro->setWordWrap(true);
    root->addWidget(intro);

    auto* path_row = new QHBoxLayout();
    catalog_db_path_ = new QLabel(page);
    catalog_db_path_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    catalog_status_ = new QLabel(page);
    catalog_refresh_ = new QPushButton("Refresh", page);
    path_row->addWidget(new QLabel("DB:", page));
    path_row->addWidget(catalog_db_path_, 1);
    path_row->addWidget(catalog_status_);
    path_row->addWidget(catalog_refresh_);
    root->addLayout(path_row);

    auto* filter_row = new QHBoxLayout();
    catalog_filter_ = new QLineEdit(page);
    catalog_filter_->setPlaceholderText("Filter any column…");
    filter_row->addWidget(new QLabel("Filter", page));
    filter_row->addWidget(catalog_filter_, 1);
    root->addLayout(filter_row);

    auto* ops = new QHBoxLayout();
    auto* add_games_btn = new QPushButton("Add games…", page);
    auto* convert_btn = new QPushButton("Optimize discs…", page);
    convert_btn->setToolTip(
        "Convert PS1, PS2 and PSP discs to CHD, which takes less space.\n"
        "The originals move to the backups folder set on the Paths tab.");
    auto* srm_btn = new QPushButton("Steam ROM Manager", page);
    srm_btn->setToolTip(
        "Open Steam ROM Manager to choose artwork.\n"
        "Then use Refresh Art from Steam on the Settings tab to bring it in.");
    auto* edit_btn = new QPushButton("Edit game…", page);
    auto* normalize_btn = new QPushButton("Normalize names…", page);
    auto* add_alias_btn = new QPushButton("Add alias…", page);
    auto* del_alias_btn = new QPushButton("Delete alias", page);
    auto* del_game_btn = new QPushButton("Delete game…", page);
    auto* view_edit_btn = new QPushButton("View edit…", page);
    auto* rollback_btn = new QPushButton("Rollback edit…", page);
    ops->addWidget(add_games_btn);
    ops->addWidget(convert_btn);
    ops->addWidget(srm_btn);
    ops->addWidget(edit_btn);
    ops->addWidget(normalize_btn);
    ops->addWidget(add_alias_btn);
    ops->addWidget(del_alias_btn);
    ops->addWidget(del_game_btn);
    ops->addWidget(view_edit_btn);
    ops->addWidget(rollback_btn);
    ops->addStretch(1);
    root->addLayout(ops);

    auto* tables = new QTabWidget(page);

    catalog_meta_table_ = new QTableWidget(page);
    catalog_meta_table_->setColumnCount(16);
    catalog_meta_table_->setHorizontalHeaderLabels({
        "system_key",
        "system_name",
        "display_name",
        "version",
        "canonical_name",
        "core_name",
        "language",
        "region",
        "content_stem",
        "created_at",
        "updated_at",
        "source",
        "content_path",
        "asset_key",
        "identity_key",
        "game_id",
    });
    setup_flat_table(catalog_meta_table_);
    catalog_meta_table_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(
        catalog_meta_table_,
        &QTableWidget::customContextMenuRequested,
        this,
        [this](const QPoint& pos) {
            const auto index = catalog_meta_table_->indexAt(pos);
            if (!index.isValid()) {
                return;
            }
            catalog_meta_table_->selectRow(index.row());
            const auto selected = selected_meta_row(catalog_meta_table_);
            if (!selected || selected->game_id.empty()) {
                return;
            }

            std::optional<std::vector<std::pair<std::string, bool>>> users;
            try {
                GameMetaStore meta;
                if (!meta.ready()) {
                    users = std::nullopt;
                } else {
                    std::unordered_set<std::string> blocked;
                    for (const auto& row : meta.list_user_game_blocks()) {
                        if (row.game_id == selected->game_id) {
                            blocked.insert(row.username);
                        }
                    }
                    users.emplace();
                    for (const auto& username : list_save_users(save_root_path())) {
                        users->emplace_back(username, blocked.contains(username));
                    }
                }
            } catch (...) {
                users = std::nullopt;
            }

            QMenu menu(catalog_meta_table_);
            auto* heading = menu.addAction(QStringLiteral("Block for user"));
            heading->setEnabled(false);
            menu.addSeparator();
            if (!users.has_value()) {
                auto* missing = menu.addAction(QStringLiteral("Game database is not available"));
                missing->setEnabled(false);
            } else if (users->empty()) {
                auto* none = menu.addAction(QStringLiteral("No users"));
                none->setEnabled(false);
            } else {
                const auto game_id = selected->game_id;
                const auto system_key = selected->system_key;
                const auto label = QString::fromStdString(
                    selected->display_name.empty() ? selected->game_id : selected->display_name);
                for (const auto& [username, blocked] : *users) {
                    auto* box = new QCheckBox(QString::fromStdString(username), &menu);
                    box->setChecked(blocked);
                    box->setToolTip(QStringLiteral(
                        "Checked users do not see this game after they connect."));
                    box->setStyleSheet(QStringLiteral("QCheckBox { padding: 4px 16px 4px 8px; }"));
                    auto* action = new QWidgetAction(&menu);
                    action->setDefaultWidget(box);
                    menu.addAction(action);
                    connect(box, &QCheckBox::toggled, &menu, [this, game_id, system_key, label, username, box](bool checked) {
                        bool ok = false;
                        try {
                            GameMetaStore meta;
                            if (meta.ready()) {
                                ok = checked
                                    ? meta.block_user_game(username, game_id, system_key)
                                    : meta.unblock_user_game(username, game_id);
                            }
                        } catch (...) {
                            ok = false;
                        }
                        if (!ok) {
                            const QSignalBlocker block(box);
                            box->setChecked(!checked);
                            QMessageBox::warning(
                                this,
                                QStringLiteral("Block for user"),
                                QStringLiteral("Could not update the block for %1.")
                                    .arg(QString::fromStdString(username)));
                            return;
                        }
                        append_log(
                            host_log_,
                            QStringLiteral("[users] %1 game %2 for %3")
                                .arg(checked ? QStringLiteral("block") : QStringLiteral("unblock"),
                                     QString::fromStdString(game_id),
                                     QString::fromStdString(username)));
                        if (saves_status_ != nullptr) {
                            saves_status_->setText(
                                checked
                                    ? QStringLiteral("Blocked “%1” for %2 (hidden from their catalog).")
                                          .arg(label, QString::fromStdString(username))
                                    : QStringLiteral("Unblocked “%1” for %2.")
                                          .arg(label, QString::fromStdString(username)));
                        }
                        refresh_saves_blocked_list();
                    });
                }
            }
            menu.exec(catalog_meta_table_->viewport()->mapToGlobal(pos));
        });
    tables->addTab(catalog_meta_table_, "game_meta");

    catalog_aliases_table_ = new QTableWidget(page);
    catalog_aliases_table_->setColumnCount(4);
    catalog_aliases_table_->setHorizontalHeaderLabels({
        "alias_kind",
        "alias_value",
        "system_key",
        "game_id",
    });
    setup_flat_table(catalog_aliases_table_);
    tables->addTab(catalog_aliases_table_, "game_aliases");

    catalog_user_games_table_ = new QTableWidget(page);
    catalog_user_games_table_->setColumnCount(4);
    catalog_user_games_table_->setHorizontalHeaderLabels({
        "username",
        "game_id",
        "system_key",
        "last_played_at",
    });
    setup_flat_table(catalog_user_games_table_);
    tables->addTab(catalog_user_games_table_, "user_games");

    catalog_edits_table_ = new QTableWidget(page);
    catalog_edits_table_->setColumnCount(8);
    catalog_edits_table_->setHorizontalHeaderLabels({
        "edit_id",
        "edited_at",
        "op",
        "display_name",
        "old_game_id",
        "new_game_id",
        "before_summary",
        "note",
    });
    setup_flat_table(catalog_edits_table_);
    tables->addTab(catalog_edits_table_, "edits");

    catalog_play_modes_table_ = new QTableWidget(page);
    catalog_play_modes_table_->setColumnCount(10);
    catalog_play_modes_table_->setHorizontalHeaderLabels({
        "system",
        "display_name",
        "version",
        "single",
        "multi",
        "min_players",
        "max_players",
        "updated_at",
        "source",
        "game_id",
    });
    setup_flat_table(catalog_play_modes_table_);
    tables->addTab(catalog_play_modes_table_, "play_modes");

    root->addWidget(tables, 1);

    connect(catalog_refresh_, &QPushButton::clicked, this, [this] { refresh_catalog_browser(); });
    connect(catalog_filter_, &QLineEdit::textChanged, this, [this] { refresh_catalog_browser(); });

    connect(add_games_btn, &QPushButton::clicked, this, [this] {
        GameImportOptions options;
        options.rom_root = rom_root_path();
        options.meta_root = meta_root_path();
        options.dlc_root = dlc_root_path();
        AddGamesDialog dialog(options, host_running(), this);
        dialog.exec();
        if (dialog.registered_any()) {
            refresh_catalog_browser();
            if (!host_running()) {
                load_host_games();
            }
        }
    });

    connect(convert_btn, &QPushButton::clicked, this, [this] {
        if (host_running()) {
            QMessageBox::information(
                this, "Optimize discs",
                "Stop the host first. It would go on launching the files this replaces.");
            return;
        }
        DiscConvertOptions options;
        options.rom_root = rom_root_path();
        options.meta_root = meta_root_path();
        options.backup_root = backup_root_path();
        ConvertDiscsDialog dialog(options, this);
        dialog.exec();
        if (dialog.converted_any()) {
            refresh_catalog_browser();
            load_host_games();
        }
    });

    connect(srm_btn, &QPushButton::clicked, this, [this] {
        const auto manager =
            find_steam_rom_manager(path_field_text(paths_.steam_rom_manager), rom_root_path());
        if (manager.program.isEmpty()) {
            QMessageBox::information(this, "Steam ROM Manager", manager.problem);
        } else if (!launch_steam_rom_manager(manager)) {
            QMessageBox::warning(
                this, "Steam ROM Manager", QStringLiteral("Could not start %1.").arg(manager.program));
        } else {
            // It takes a few seconds to show a window.
            catalog_status_->setText("Opening Steam ROM Manager…");
            append_log(host_log_, QStringLiteral("[catalog] opened %1").arg(manager.program));
        }
    });

    connect(edit_btn, &QPushButton::clicked, this, [this] {
        GameMetaStore store;
        std::optional<GameMetaRecord> selected;
        if (catalog_play_modes_table_ != nullptr && catalog_play_modes_table_->isVisible()) {
            const auto game_id = selected_play_modes_game_id(catalog_play_modes_table_);
            if (!game_id) {
                QMessageBox::information(this, "Edit game", "Select a row in play_modes first.");
                return;
            }
            selected = store.find_by_id(*game_id);
            if (!selected) {
                QMessageBox::warning(
                    this,
                    "Edit game",
                    QStringLiteral("No game_meta row for %1.").arg(qstr(*game_id)));
                return;
            }
        } else {
            selected = selected_meta_row(catalog_meta_table_);
            if (!selected) {
                QMessageBox::information(this, "Edit game", "Select a row in game_meta first.");
                return;
            }
        }
        const GameMetaRecord original = *selected;
        auto modes = store.find_play_modes(original.game_id).value_or(GamePlayModesRecord{});
        if (modes.game_id.empty()) {
            modes.game_id = original.game_id;
            modes.source = original.source;
        }
        const GamePlayModesRecord original_modes = modes;
        const auto old_id = original.game_id;
        bool apply_fs = true;
        if (!edit_game_meta_dialog(this, *selected, modes, &apply_fs)) {
            return;
        }
        const bool identity_changed = !same_editable_identity(original, *selected);
        const bool modes_changed = !same_play_modes(original_modes, modes);
        if (!identity_changed && !modes_changed) {
            return;
        }
        bool modes_saved = false;
        if (modes_changed) {
            modes.game_id = old_id;
            modes.updated_at = QDateTime::currentSecsSinceEpoch();
            modes_saved = store.upsert_play_modes(modes);
            if (!modes_saved) {
                QMessageBox::warning(this, "Edit game", "Could not update play modes.");
                if (!identity_changed) {
                    return;
                }
            }
        }
        CatalogOpResult result;
        if (identity_changed) {
            result = apply_game_meta_edit(
                store, old_id, *selected, catalog_fs_from_window(this, apply_fs));
            if (modes_saved && result.ok) {
                result.effects.push_back("updated play modes");
            }
        } else {
            result.ok = true;
            result.old_game_id = old_id;
            result.new_game_id = old_id;
            result.message = "updated play modes";
            result.effects.push_back("updated play modes");
            if (store.write_meta_sidecar(original)) {
                result.effects.push_back("wrote Meta sidecar for " + original.display_name);
            }
        }
        show_op_result(this, result);
        refresh_catalog_browser();
    });

    connect(normalize_btn, &QPushButton::clicked, this, [this] {
        auto selected = selected_meta_row(catalog_meta_table_);
        if (!selected) {
            QMessageBox::information(this, "Normalize", "Select a row in game_meta first.");
            return;
        }
        const auto answer = QMessageBox::question(
            this,
            "Normalize names",
            QStringLiteral(
                "Strip region/language parentheticals and trailing “Version” from "
                "display_name / content_stem into region (and version when Rev…), "
                "re-derive canonical_name, recompute game_id/asset_key, and rename "
                "the ROM (+ Meta sidecar), matching save stems, and Art/DLC folders "
                "when those change?\n\n%1")
                .arg(qstr(selected->display_name)),
            QMessageBox::Yes | QMessageBox::No,
            QMessageBox::No);
        if (answer != QMessageBox::Yes) {
            return;
        }
        GameMetaStore store;
        const auto result = normalize_game_meta_names(
            store, selected->game_id, catalog_fs_from_window(this, true), true);
        show_op_result(this, result);
        refresh_catalog_browser();
    });

    connect(add_alias_btn, &QPushButton::clicked, this, [this] {
        auto selected = selected_meta_row(catalog_meta_table_);
        QString game_id = selected ? qstr(selected->game_id) : QString();
        if (game_id.isEmpty()) {
            bool ok = false;
            game_id = QInputDialog::getText(
                          this, "Add alias", "game_id:", QLineEdit::Normal, {}, &ok)
                          .trimmed();
            if (!ok || game_id.isEmpty()) {
                return;
            }
        }
        bool ok = false;
        const auto kind = QInputDialog::getText(
                              this,
                              "Add alias",
                              "alias_kind (content_stem, display_name, canonical, …):",
                              QLineEdit::Normal,
                              QStringLiteral("content_stem"),
                              &ok)
                              .trimmed();
        if (!ok || kind.isEmpty()) {
            return;
        }
        const auto value = QInputDialog::getText(
                               this, "Add alias", "alias_value:", QLineEdit::Normal, {}, &ok)
                               .trimmed();
        if (!ok || value.isEmpty()) {
            return;
        }
        const auto scope = QInputDialog::getText(
                               this,
                               "Add alias",
                               "system_key scope (empty = global):",
                               QLineEdit::Normal,
                               selected ? qstr(selected->system_key) : QString(),
                               &ok)
                               .trimmed();
        if (!ok) {
            return;
        }
        GameMetaStore store;
        const auto result = add_game_meta_alias(
            store,
            game_id.toStdString(),
            kind.toStdString(),
            value.toStdString(),
            scope.toStdString());
        show_op_result(this, result);
        refresh_catalog_browser();
    });

    connect(del_alias_btn, &QPushButton::clicked, this, [this] {
        if (catalog_aliases_table_ == nullptr) {
            return;
        }
        const auto rows = catalog_aliases_table_->selectionModel()->selectedRows();
        if (rows.isEmpty()) {
            QMessageBox::information(this, "Delete alias", "Select a row in game_aliases first.");
            return;
        }
        const int row = rows.front().row();
        auto text = [&](int col) {
            const auto* item = catalog_aliases_table_->item(row, col);
            return item != nullptr ? item->text() : QString();
        };
        const auto kind = text(0);
        const auto value = text(1);
        const auto scope = text(2);
        if (QMessageBox::question(
                this,
                "Delete alias",
                QStringLiteral("Delete alias %1 = %2 (scope %3)?")
                    .arg(kind, value, scope.isEmpty() ? QStringLiteral("(global)") : scope))
            != QMessageBox::Yes) {
            return;
        }
        GameMetaStore store;
        const auto result = delete_game_meta_alias(
            store, kind.toStdString(), value.toStdString(), scope.toStdString());
        show_op_result(this, result);
        refresh_catalog_browser();
    });

    connect(del_game_btn, &QPushButton::clicked, this, [this] {
        auto selected = selected_meta_row(catalog_meta_table_);
        if (!selected) {
            QMessageBox::information(this, "Delete game", "Select a row in game_meta first.");
            return;
        }
        if (QMessageBox::warning(
                this,
                "Delete game",
                QStringLiteral(
                    "Delete game_meta + aliases (+ user_games) for:\n%1\n\n"
                    "On-disk saves and Art folders are NOT deleted.")
                    .arg(qstr(selected->display_name)),
                QMessageBox::Yes | QMessageBox::No,
                QMessageBox::No)
            != QMessageBox::Yes) {
            return;
        }
        GameMetaStore store;
        const auto result = delete_game_meta_entry(store, selected->game_id, true);
        show_op_result(this, result);
        refresh_catalog_browser();
    });

    connect(view_edit_btn, &QPushButton::clicked, this, [this] {
        const auto id = selected_edit_id(catalog_edits_table_);
        if (!id) {
            QMessageBox::information(this, "View edit", "Select a row in the edits tab first.");
            return;
        }
        GameMetaEditLog log;
        auto entry = log.find_edit(*id);
        if (!entry) {
            QMessageBox::warning(this, "View edit", "edit_id not found.");
            return;
        }
        const auto before = game_meta_record_to_json(entry->before);
        const auto after = game_meta_record_to_json(entry->after);
        QString effects;
        for (const auto& line : entry->effects) {
            effects += QStringLiteral("• ") + qstr(line) + QStringLiteral("\n");
        }
        QMessageBox::information(
            this,
            QStringLiteral("Edit #%1").arg(*id),
            QStringLiteral("op: %1\nedited_at: %2\nnote: %3\n\n"
                           "BEFORE:\n%4\n\nAFTER:\n%5\n\nEffects:\n%6")
                .arg(qstr(entry->op))
                .arg(entry->edited_at)
                .arg(qstr(entry->note))
                .arg(qstr(before))
                .arg(qstr(after))
                .arg(effects));
    });

    connect(rollback_btn, &QPushButton::clicked, this, [this] {
        const auto id = selected_edit_id(catalog_edits_table_);
        if (!id) {
            QMessageBox::information(this, "Rollback", "Select a row in the edits tab first.");
            return;
        }
        GameMetaEditLog log;
        auto entry = log.find_edit(*id);
        if (!entry) {
            QMessageBox::warning(this, "Rollback", "edit_id not found.");
            return;
        }
        if (QMessageBox::question(
                this,
                "Rollback edit",
                QStringLiteral(
                    "Restore the BEFORE snapshot from edit #%1?\n\n"
                    "%2 → %3\n\n"
                    "This recomputes game_id/asset_key and can rename the ROM, Art, saves, and DLC.")
                    .arg(*id)
                    .arg(qstr(entry->after.display_name))
                    .arg(qstr(entry->before.display_name)),
                QMessageBox::Yes | QMessageBox::No,
                QMessageBox::No)
            != QMessageBox::Yes) {
            return;
        }
        GameMetaStore store;
        const auto result =
            rollback_game_meta_edit(store, *id, catalog_fs_from_window(this, true));
        show_op_result(this, result);
        refresh_catalog_browser();
    });

    refresh_catalog_browser();
    return page;
}

void MainWindow::refresh_catalog_browser() {
    if (catalog_meta_table_ == nullptr || catalog_aliases_table_ == nullptr
        || catalog_user_games_table_ == nullptr) {
        return;
    }

    GameMetaStore meta;
    GameMetaEditLog edits;
    catalog_db_path_->setText(
        QStringLiteral("%1\nedits: %2")
            .arg(QString::fromStdString(meta.path().string()),
                 QString::fromStdString(edits.path().string())));
    if (!meta.ready()) {
        catalog_meta_table_->setRowCount(0);
        catalog_aliases_table_->setRowCount(0);
        catalog_user_games_table_->setRowCount(0);
        if (catalog_edits_table_ != nullptr) {
            catalog_edits_table_->setRowCount(0);
        }
        if (catalog_play_modes_table_ != nullptr) {
            catalog_play_modes_table_->setRowCount(0);
        }
        catalog_status_->setText("DB not open");
        return;
    }

    const auto filter = catalog_filter_ != nullptr
        ? catalog_filter_->text().trimmed().toLower()
        : QString();

    const auto games = meta.list_games();
    const auto aliases = meta.list_aliases();
    const auto user_games = meta.list_user_games();
    const auto play_modes = meta.list_play_modes();
    const auto edit_rows = edits.ready() ? edits.list_edits() : std::vector<GameMetaEditRecord>{};

    catalog_meta_table_->setSortingEnabled(false);
    catalog_meta_table_->setRowCount(0);
    int meta_shown = 0;
    int identity_mismatches = 0;
    QStringList mismatch_samples;
    for (const auto& game : games) {
        const QStringList cells = {
            qstr(game.system_key),
            qstr(game.system_name),
            qstr(game.display_name),
            qstr(game.version),
            qstr(game.canonical_name),
            qstr(game.core_name),
            qstr(game.language),
            qstr(game.region),
            qstr(game.content_stem),
            format_epoch_local(game.created_at),
            format_epoch_local(game.updated_at),
            qstr(game.source),
            qstr(game.content_path),
            qstr(game.asset_key),
            qstr(game.identity_key),
            qstr(game.game_id),
        };
        if (!row_matches_filter(cells, filter)) {
            continue;
        }
        GameIdentity identity = GameIdentity::from_parts(
            game.system_key,
            game.canonical_name,
            game.version,
            game.language,
            game.region);
        // Compare stored derived fields against parts → identity_key → game_id.
        identity.identity_key = game.identity_key;
        identity.game_id = game.game_id;
        const bool id_ok = identity.matches();
        if (!id_ok) {
            ++identity_mismatches;
            if (mismatch_samples.size() < 5) {
                const auto expected = GameIdentity::from_parts(identity.parts);
                mismatch_samples.push_back(
                    QStringLiteral("%1 → expected game_id %2")
                        .arg(qstr(game.display_name.empty() ? game.game_id : game.display_name),
                             qstr(expected.game_id.empty() ? "(empty)" : expected.game_id)));
            }
        }
        const int row = catalog_meta_table_->rowCount();
        catalog_meta_table_->insertRow(row);
        constexpr int kCreatedAtCol = 9;
        constexpr int kUpdatedAtCol = 10;
        constexpr int kIdentityKeyCol = 14;
        constexpr int kGameIdCol = 15;
        for (int col = 0; col < cells.size(); ++col) {
            QTableWidgetItem* item = nullptr;
            if (col == kCreatedAtCol) {
                item = epoch_cell(game.created_at);
            } else if (col == kUpdatedAtCol) {
                item = epoch_cell(game.updated_at);
            } else {
                item = cell(cells[col]);
            }
            if (!id_ok) {
                item->setForeground(QBrush(QColor(0xB0, 0x00, 0x20)));
                if (col == kIdentityKeyCol || col == kGameIdCol) {
                    const auto expected = GameIdentity::from_parts(identity.parts);
                    item->setToolTip(
                        QStringLiteral(
                            "Stored identity does not match parts → identity_key → game_id\n"
                            "stored identity_key:\n%1\n\n"
                            "expected identity_key:\n%2\n\n"
                            "stored game_id:   %3\n"
                            "expected game_id: %4")
                            .arg(qstr(game.identity_key),
                                 qstr(expected.identity_key),
                                 qstr(game.game_id),
                                 qstr(expected.game_id)));
                }
            }
            catalog_meta_table_->setItem(row, col, item);
        }
        ++meta_shown;
    }
    catalog_meta_table_->setSortingEnabled(true);
    catalog_meta_table_->resizeColumnsToContents();

    catalog_aliases_table_->setSortingEnabled(false);
    catalog_aliases_table_->setRowCount(0);
    int alias_shown = 0;
    for (const auto& alias : aliases) {
        const QStringList cells = {
            qstr(alias.alias_kind),
            qstr(alias.alias_value),
            qstr(alias.system_key),
            qstr(alias.game_id),
        };
        if (!row_matches_filter(cells, filter)) {
            continue;
        }
        const int row = catalog_aliases_table_->rowCount();
        catalog_aliases_table_->insertRow(row);
        for (int col = 0; col < cells.size(); ++col) {
            catalog_aliases_table_->setItem(row, col, cell(cells[col]));
        }
        ++alias_shown;
    }
    catalog_aliases_table_->setSortingEnabled(true);
    catalog_aliases_table_->resizeColumnsToContents();

    catalog_user_games_table_->setSortingEnabled(false);
    catalog_user_games_table_->setRowCount(0);
    int user_shown = 0;
    for (const auto& played : user_games) {
        const QStringList cells = {
            qstr(played.username),
            qstr(played.game_id),
            qstr(played.system_key),
            QString::number(played.last_played_at),
        };
        if (!row_matches_filter(cells, filter)) {
            continue;
        }
        const int row = catalog_user_games_table_->rowCount();
        catalog_user_games_table_->insertRow(row);
        for (int col = 0; col < cells.size(); ++col) {
            catalog_user_games_table_->setItem(row, col, cell(cells[col]));
        }
        ++user_shown;
    }
    catalog_user_games_table_->setSortingEnabled(true);
    catalog_user_games_table_->resizeColumnsToContents();

    int edits_shown = 0;
    if (catalog_edits_table_ != nullptr) {
        catalog_edits_table_->setSortingEnabled(false);
        catalog_edits_table_->setRowCount(0);
        for (const auto& edit : edit_rows) {
            const QString before_summary = QStringLiteral("%1 | %2 | region=%3")
                                               .arg(qstr(edit.before.system_key),
                                                    qstr(edit.before.canonical_name),
                                                    qstr(edit.before.region));
            const QStringList cells = {
                QString::number(edit.edit_id),
                format_epoch_local(edit.edited_at),
                qstr(edit.op),
                qstr(edit.after.display_name.empty() ? edit.before.display_name
                                                     : edit.after.display_name),
                qstr(edit.old_game_id),
                qstr(edit.new_game_id),
                before_summary,
                qstr(edit.note),
            };
            if (!row_matches_filter(cells, filter)) {
                continue;
            }
            const int row = catalog_edits_table_->rowCount();
            catalog_edits_table_->insertRow(row);
            for (int col = 0; col < cells.size(); ++col) {
                auto* item = (col == 1) ? epoch_cell(edit.edited_at) : cell(cells[col]);
                catalog_edits_table_->setItem(row, col, item);
            }
            ++edits_shown;
        }
        catalog_edits_table_->setSortingEnabled(true);
        catalog_edits_table_->resizeColumnsToContents();
    }

    int modes_shown = 0;
    if (catalog_play_modes_table_ != nullptr) {
        std::unordered_map<std::string, const GameMetaRecord*> game_by_id;
        game_by_id.reserve(games.size());
        for (const auto& game : games) {
            game_by_id.emplace(game.game_id, &game);
        }

        catalog_play_modes_table_->setSortingEnabled(false);
        catalog_play_modes_table_->setRowCount(0);
        for (const auto& modes : play_modes) {
            const auto game_it = game_by_id.find(modes.game_id);
            const QString system =
                game_it == game_by_id.end() ? QString() : qstr(game_it->second->system_key);
            const QString display_name =
                game_it == game_by_id.end() ? QString() : qstr(game_it->second->display_name);
            const QString version =
                game_it == game_by_id.end() ? QString() : qstr(game_it->second->version);
            const QStringList cells = {
                system,
                display_name,
                version,
                modes.supports_singleplayer ? QStringLiteral("true") : QStringLiteral("false"),
                modes.supports_multiplayer ? QStringLiteral("true") : QStringLiteral("false"),
                QString::number(modes.min_players),
                QString::number(modes.max_players),
                format_epoch_local(modes.updated_at),
                qstr(modes.source),
                qstr(modes.game_id),
            };
            if (!row_matches_filter(cells, filter)) {
                continue;
            }
            const int row = catalog_play_modes_table_->rowCount();
            catalog_play_modes_table_->insertRow(row);
            for (int col = 0; col < cells.size(); ++col) {
                auto* item = (col == 7) ? epoch_cell(modes.updated_at) : cell(cells[col]);
                catalog_play_modes_table_->setItem(row, col, item);
            }
            ++modes_shown;
        }
        catalog_play_modes_table_->setSortingEnabled(true);
        catalog_play_modes_table_->resizeColumnsToContents();
    }

    QString status = QStringLiteral(
                         "game_meta %1/%2 · aliases %3/%4 · user_games %5/%6 · play_modes %7/%8 · edits %9/%10")
                         .arg(meta_shown)
                         .arg(static_cast<int>(games.size()))
                         .arg(alias_shown)
                         .arg(static_cast<int>(aliases.size()))
                         .arg(user_shown)
                         .arg(static_cast<int>(user_games.size()))
                         .arg(modes_shown)
                         .arg(static_cast<int>(play_modes.size()))
                         .arg(edits_shown)
                         .arg(static_cast<int>(edit_rows.size()));
    if (identity_mismatches == 0) {
        status += QStringLiteral(" · identity ok (%1 shown)").arg(meta_shown);
    } else {
        status += QStringLiteral(" · IDENTITY MISMATCH %1/%2 shown")
                      .arg(identity_mismatches)
                      .arg(meta_shown);
        if (!mismatch_samples.isEmpty()) {
            status += QStringLiteral(" — ") + mismatch_samples.join(QStringLiteral("; "));
        }
    }
    catalog_status_->setText(status);
}

#endif // ARCHSTREAMER_HAS_HOST

} // namespace archstreamer::gui
