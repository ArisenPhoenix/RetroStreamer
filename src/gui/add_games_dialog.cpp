#include "add_games_dialog.hpp"

#include "host/catalog/game_recognition.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <initializer_list>
#include <utility>

namespace archstreamer::gui {
namespace {

QString qstr(const std::string& value) {
    return QString::fromStdString(value);
}

QString lines(const std::vector<std::string>& values) {
    QStringList out;
    for (const auto& value : values) {
        out << qstr(value);
    }
    return out.join(QLatin1Char('\n'));
}

/** "Zelda: Copying the game, 10.8 of 16.0 GB…" */
QString progress_text(const GameImportProgress& state) {
    auto text = qstr(state.step);
    if (!state.current.empty()) {
        text = QStringLiteral("%1: %2").arg(qstr(state.current), text);
    }
    constexpr double kMb = 1e6;
    constexpr double kGb = 1e9;
    const auto total = static_cast<double>(state.step_total);
    const auto done = std::min(static_cast<double>(state.step_done), total);
    if (total >= kGb) {
        text += QStringLiteral(", %1 of %2 GB").arg(done / kGb, 0, 'f', 1).arg(total / kGb, 0, 'f', 1);
    } else if (total >= 10 * kMb) {
        text += QStringLiteral(", %1 of %2 MB").arg(done / kMb, 0, 'f', 0).arg(total / kMb, 0, 'f', 0);
    }
    return text + QStringLiteral("…");
}

} // namespace

/** One game's fields. */
class GameImportCard final : public QGroupBox {
    Q_OBJECT

public:
    explicit GameImportCard(QWidget* parent) : QGroupBox(parent) {
        auto* form = new QFormLayout(this);

        path_ = new QLineEdit(this);
        path_->setPlaceholderText("The game's file, wherever it is now");
        auto* browse = new QPushButton("Browse…", this);
        auto* remove = new QPushButton("Remove", this);
        auto* path_row = new QHBoxLayout();
        path_row->addWidget(path_, 1);
        path_row->addWidget(browse);
        path_row->addWidget(remove);
        form->addRow("File", path_row);

        system_ = new QComboBox(this);
        system_->setPlaceholderText("Choose the system");
        form->addRow("System", system_);
        name_ = new QLineEdit(this);
        form->addRow("Name", name_);

        version_ = new QLineEdit(this);
        version_->setPlaceholderText("Empty for the original release");
        language_ = new QLineEdit("en", this);
        region_ = new QLineEdit(this);
        region_->setPlaceholderText("Optional");
        auto* build_row = new QHBoxLayout();
        build_row->addWidget(version_, 2);
        build_row->addWidget(new QLabel("Language", this));
        build_row->addWidget(language_, 1);
        build_row->addWidget(new QLabel("Region", this));
        build_row->addWidget(region_, 1);
        form->addRow("Version", build_row);

        single_ = new QCheckBox("Singleplayer", this);
        single_->setChecked(true);
        multi_ = new QCheckBox("Multiplayer", this);
        min_players_ = new QSpinBox(this);
        max_players_ = new QSpinBox(this);
        for (auto* spin : {min_players_, max_players_}) {
            spin->setRange(1, MaxRetroArchPorts);
        }
        auto* player_row = new QHBoxLayout();
        player_row->addWidget(single_);
        player_row->addWidget(multi_);
        player_row->addSpacing(12);
        player_row->addWidget(new QLabel("Players", this));
        player_row->addWidget(min_players_);
        player_row->addWidget(new QLabel("to", this));
        player_row->addWidget(max_players_);
        player_row->addStretch(1);
        form->addRow("Modes", player_row);

        switch_box_ = new QWidget(this);
        auto* switch_form = new QFormLayout(switch_box_);
        switch_form->setContentsMargins(0, 0, 0, 0);
        addons_ = new QCheckBox("Has an update or DLC", switch_box_);
        addons_->setToolTip("Registers the game through an .m3m file, which links them to it.");
        switch_form->addRow("", addons_);
        addons_box_ = new QWidget(switch_box_);
        auto* addons_form = new QFormLayout(addons_box_);
        addons_form->setContentsMargins(0, 0, 0, 0);
        title_id_ = new QLineEdit(addons_box_);
        title_id_->setPlaceholderText("16 hex digits, like 0100ABF008968000");
        patch_title_id_ = new QLineEdit(addons_box_);
        patch_title_id_->setPlaceholderText("Worked out from the title ID");
        base_ = new QLineEdit(addons_box_);
        base_->setPlaceholderText("Same as the name");
        texture_pack_ = new QLineEdit(addons_box_);
        texture_pack_->setPlaceholderText("Optional folder or .7z, .zip or .rar; used where it is");
        auto* browse_pack = new QPushButton("Browse…", addons_box_);
        auto* pack_row = new QHBoxLayout();
        pack_row->addWidget(texture_pack_, 1);
        pack_row->addWidget(browse_pack);
        addon_files_ = new QLabel(addons_box_);
        addon_files_->setWordWrap(true);
        auto* add_addons = new QPushButton("Add files…", addons_box_);
        clear_addons_ = new QPushButton("Clear", addons_box_);
        auto* addon_row = new QHBoxLayout();
        addon_row->addWidget(addon_files_, 1);
        addon_row->addWidget(add_addons);
        addon_row->addWidget(clear_addons_);
        addons_form->addRow("Files", addon_row);
        addons_form->addRow("Title ID", title_id_);
        addons_form->addRow("Patch title ID", patch_title_id_);
        addons_form->addRow("Base game", base_);
        addons_form->addRow("Texture pack", pack_row);
        switch_form->addRow(addons_box_);
        form->addRow(switch_box_);

        status_ = new QLabel(this);
        status_->setWordWrap(true);
        status_->setTextFormat(Qt::PlainText);
        status_->setTextInteractionFlags(Qt::TextSelectableByMouse);
        form->addRow(status_);

        connect(browse, &QPushButton::clicked, this, &GameImportCard::browse_clicked);
        connect(remove, &QPushButton::clicked, this, &GameImportCard::remove_clicked);
        connect(browse_pack, &QPushButton::clicked, this, [this] {
            const auto path = QFileDialog::getOpenFileName(
                this, "Choose the texture pack", path_->text(),
                "Texture packs (*.7z *.zip *.rar);;All files (*)");
            if (!path.isEmpty()) {
                texture_pack_->setText(path);
            }
        });
        connect(path_, &QLineEdit::editingFinished, this, [this] {
            const auto path = path_->text().trimmed();
            if (path != read_path_ && !path.isEmpty()) {
                read_path_ = path;
                emit path_entered(path);
            }
        });
        connect(add_addons, &QPushButton::clicked, this, &GameImportCard::addons_clicked);
        connect(clear_addons_, &QPushButton::clicked, this, [this] {
            found_.addons.clear();
            show_switch_fields();
            emit changed();
        });
        for (auto* edit : {path_, name_, version_, language_, region_, title_id_,
                           patch_title_id_, base_, texture_pack_}) {
            connect(edit, &QLineEdit::textChanged, this, &GameImportCard::changed);
        }
        for (auto* box : {single_, multi_, addons_}) {
            connect(box, &QCheckBox::toggled, this, &GameImportCard::changed);
        }
        for (auto* spin : {min_players_, max_players_}) {
            connect(spin, &QSpinBox::valueChanged, this, &GameImportCard::changed);
        }
        connect(system_, &QComboBox::currentIndexChanged, this, &GameImportCard::changed);
        connect(system_, &QComboBox::currentIndexChanged, this, &GameImportCard::show_switch_fields);
        connect(addons_, &QCheckBox::toggled, this, &GameImportCard::show_switch_fields);
        connect(multi_, &QCheckBox::toggled, this, [this](bool on) {
            if (on && max_players_->value() < 2) {
                max_players_->setValue(2);
            }
        });
        // Scrolling the list must not change whatever is under the pointer.
        for (QWidget* widget : std::initializer_list<QWidget*>{system_, min_players_, max_players_}) {
            widget->setFocusPolicy(Qt::StrongFocus);
            widget->installEventFilter(this);
        }
        show_switch_fields();
    }

    bool eventFilter(QObject* watched, QEvent* event) override {
        if (event->type() == QEvent::Wheel) {
            event->ignore();
            return true;
        }
        return QGroupBox::eventFilter(watched, event);
    }

    /** Fill in the card from what was found out about a file. */
    void set_found(const GameImportRequest& found) {
        found_ = found;
        read_path_ = qstr(found.source.string());
        {
            const QSignalBlocker block(this);
            path_->setText(read_path_);
            system_->clear();
            // An archive's systems are those of the game in it.
            for (const auto& system : import_systems_for(
                     found.member.empty() ? found.source : std::filesystem::path(found.member))) {
                system_->addItem(qstr(system.name), qstr(system.key));
            }
            system_->setCurrentIndex(system_->findData(qstr(found.system_key)));
            name_->setText(qstr(found.display_name));
            version_->setText(qstr(found.version));
            language_->setText(qstr(found.language));
            region_->setText(qstr(found.region));
            single_->setChecked(found.supports_singleplayer);
            multi_->setChecked(found.supports_multiplayer);
            min_players_->setValue(found.min_players);
            max_players_->setValue(found.max_players);
            title_id_->setText(qstr(found.title_id));
            addons_->setChecked(found.switch_addons);
        }
        show_switch_fields();
        emit changed();
    }

    /** Add updates and DLC chosen for this game, replacing older files for the same thing. */
    void add_addons(const std::vector<GameImportAddon>& addons) {
        for (const auto& addon : addons) {
            std::erase_if(found_.addons, [&](const auto& old) {
                return !old.title_id.empty() && old.title_id == addon.title_id;
            });
            found_.addons.push_back(addon);
            if (addon.update && !addon.version.empty()) {
                version_->setText(qstr(addon.version));
            }
            // The update's and DLC's ids are the game's plus a few low bits.
            if (title_id_->text().trimmed().isEmpty() && addon.title_id.size() == 16) {
                const auto id = std::stoull(addon.title_id, nullptr, 16) & ~0x1FFFull;
                title_id_->setText(QStringLiteral("%1").arg(id, 16, 16, QLatin1Char('0')).toUpper());
            }
        }
        show_switch_fields();
        emit changed();
    }

    bool empty() const { return path_->text().trimmed().isEmpty(); }

    GameImportRequest request() const {
        const auto text = [](const QLineEdit* edit) { return edit->text().trimmed().toStdString(); };
        // The path may have been edited since the file was looked at.
        auto out = text(path_) == found_.source.string() ? found_ : GameImportRequest{};
        out.source = text(path_);
        out.system_key = system_->currentData().toString().toStdString();
        out.display_name = text(name_);
        out.version = text(version_);
        out.language = text(language_);
        out.region = text(region_);
        out.supports_singleplayer = single_->isChecked();
        out.supports_multiplayer = multi_->isChecked();
        out.min_players = static_cast<std::uint8_t>(min_players_->value());
        out.max_players = static_cast<std::uint8_t>(max_players_->value());
        out.title_id = text(title_id_);
        out.switch_addons = addons_->isChecked() || !out.addons.empty();
        out.patch_title_id = text(patch_title_id_);
        out.base = text(base_);
        out.texture_pack = text(texture_pack_);
        return out;
    }

    void show_plan(const GameImportPlan& plan) {
        if (!plan.problems.empty()) {
            show_problem(lines(plan.problems));
            return;
        }
        auto text = QStringLiteral("Will be registered as %1").arg(qstr(plan.catalog_path.string()));
        if (!plan.notes.empty()) {
            text += QLatin1Char('\n') + lines(plan.notes);
        }
        status_->setStyleSheet({});
        status_->setText(text);
    }

    void show_problem(const QString& text) {
        status_->setStyleSheet(QStringLiteral("color: #d9534f;"));
        status_->setText(text);
    }

    void clear_status() { status_->clear(); }

signals:
    void changed();
    void browse_clicked();
    void remove_clicked();
    void path_entered(const QString& path);
    void addons_clicked();

private:
    void show_switch_fields() {
        // An .m3m already holds these.
        const bool is_switch = system_->currentData().toString() == QLatin1String("switch")
            && QFileInfo(path_->text()).suffix().toLower() != QLatin1String("m3m");
        switch_box_->setVisible(is_switch);
        const auto& files = found_.addons;
        if (!files.empty()) {
            const QSignalBlocker block(addons_);
            addons_->setChecked(true);
        }
        addons_->setEnabled(files.empty());
        clear_addons_->setVisible(!files.empty());
        QStringList names;
        QStringList summary;
        int dlc = 0;
        for (const auto& file : files) {
            names << qstr((file.member.empty() ? file.source : std::filesystem::path(file.member))
                              .filename().string());
            dlc += file.update ? 0 : 1;
            if (file.update) {
                summary << QStringLiteral("Update %1").arg(qstr(file.version)).trimmed();
            }
        }
        if (dlc > 0) {
            summary << QStringLiteral("%1 DLC").arg(dlc);
        }
        addon_files_->setText(files.empty() ? QStringLiteral("None chosen; you can add them to the DLC folder later")
                                            : summary.join(QStringLiteral(", ")));
        addon_files_->setToolTip(names.join(QLatin1Char('\n')));
        addons_box_->setVisible(addons_->isChecked());
    }

    /** What looking at the file found; the fields below may have changed some of it. */
    GameImportRequest found_;
    /** The path that was last looked at. */
    QString read_path_;
    QLineEdit* path_ = nullptr;
    QComboBox* system_ = nullptr;
    QLineEdit* name_ = nullptr;
    QLineEdit* version_ = nullptr;
    QLineEdit* language_ = nullptr;
    QLineEdit* region_ = nullptr;
    QCheckBox* single_ = nullptr;
    QCheckBox* multi_ = nullptr;
    QSpinBox* min_players_ = nullptr;
    QSpinBox* max_players_ = nullptr;
    QWidget* switch_box_ = nullptr;
    QLineEdit* title_id_ = nullptr;
    QCheckBox* addons_ = nullptr;
    QWidget* addons_box_ = nullptr;
    QLabel* addon_files_ = nullptr;
    QPushButton* clear_addons_ = nullptr;
    QLineEdit* patch_title_id_ = nullptr;
    QLineEdit* base_ = nullptr;
    QLineEdit* texture_pack_ = nullptr;
    QLabel* status_ = nullptr;
};

AddGamesDialog::AddGamesDialog(GameImportOptions options, bool host_running, QWidget* parent)
    : QDialog(parent), options_(std::move(options)), host_running_(host_running) {
    setWindowTitle("Add games");
    resize(760, 640);
    auto* root = new QVBoxLayout(this);

    auto* intro = new QLabel(
        "Choose games, or a folder to look for them in, and check the details. Archives are "
        "unpacked for you. Registering puts each game in the Games folder under the name the "
        "catalog expects, with its Meta file.",
        this);
    intro->setWordWrap(true);
    root->addWidget(intro);

    scroll_ = new QScrollArea(this);
    scroll_->setWidgetResizable(true);
    auto* list = new QWidget(scroll_);
    card_layout_ = new QVBoxLayout(list);
    add_ = new QPushButton("+ Add another game", list);
    add_folder_ = new QPushButton("Look in a folder…", list);
    add_folder_->setToolTip("Finds the games directly in a folder, and any updates and DLC that go with them.");
    auto* add_row = new QHBoxLayout();
    add_row->addWidget(add_, 1);
    add_row->addWidget(add_folder_, 1);
    card_layout_->addLayout(add_row);
    card_layout_->addStretch(1);
    scroll_->setWidget(list);
    root->addWidget(scroll_, 1);

    move_ = new QCheckBox("Move files into the library instead of copying them", this);
    root->addWidget(move_);
    notes_ = new QLabel(this);
    notes_->setWordWrap(true);
    notes_->setTextFormat(Qt::PlainText);
    notes_->hide();
    root->addWidget(notes_);
    status_ = new QLabel(this);
    status_->setWordWrap(true);
    root->addWidget(status_);
    progress_ = new QProgressBar(this);
    progress_->setRange(0, 1000);
    progress_->hide();
    root->addWidget(progress_);

    auto* buttons = new QHBoxLayout();
    register_ = new QPushButton("Register", this);
    cancel_ = new QPushButton("Cancel", this);
    // Enter in a field must not start copying.
    for (auto* button : {add_, add_folder_, register_, cancel_}) {
        button->setAutoDefault(false);
    }
    buttons->addStretch(1);
    buttons->addWidget(register_);
    buttons->addWidget(cancel_);
    root->addLayout(buttons);

    check_timer_ = new QTimer(this);
    check_timer_->setSingleShot(true);
    check_timer_->setInterval(250);
    connect(check_timer_, &QTimer::timeout, this, &AddGamesDialog::check);
    connect(add_, &QPushButton::clicked, this, [this] {
        add_card();
        check();
    });
    connect(add_folder_, &QPushButton::clicked, this, [this] {
        const auto folder = QFileDialog::getExistingDirectory(this, "Look for games in", last_folder_);
        if (!folder.isEmpty()) {
            last_folder_ = folder;
            look_at(nullptr, {folder});
        }
    });
    connect(move_, &QCheckBox::toggled, this, [this](bool on) {
        options_.move_files = on;
        context_.reset();
        check();
    });
    connect(register_, &QPushButton::clicked, this, &AddGamesDialog::start);
    connect(cancel_, &QPushButton::clicked, this, &AddGamesDialog::reject);

    add_card();
    check();
}

AddGamesDialog::~AddGamesDialog() {
    if (worker_ != nullptr) {
        stop_ = true;
        worker_->wait();
        delete worker_;
    }
}

GameImportCard* AddGamesDialog::add_card() {
    auto* card = new GameImportCard(scroll_->widget());
    for (auto* button : card->findChildren<QPushButton*>()) {
        button->setAutoDefault(false);
    }
    // Before the + button and the stretch.
    card_layout_->insertWidget(static_cast<int>(cards_.size()), card);
    cards_.push_back(card);
    connect(card, &GameImportCard::changed, this, [this] {
        register_->setEnabled(false);
        check_timer_->start();
    });
    connect(card, &GameImportCard::remove_clicked, this, [this, card] { remove_card(card); });
    connect(card, &GameImportCard::browse_clicked, this, [this, card] { look_at(card, browse("Choose games")); });
    connect(card, &GameImportCard::path_entered, this, [this, card](const QString& path) {
        look_at(card, {path});
    });
    connect(card, &GameImportCard::addons_clicked, this, [this, card] {
        look_for_addons(card, browse("Choose updates and DLC"));
    });
    // The new card has no height until the layout has run.
    QTimer::singleShot(0, this, [this] {
        scroll_->verticalScrollBar()->setValue(scroll_->verticalScrollBar()->maximum());
    });
    return card;
}

void AddGamesDialog::remove_card(GameImportCard* card) {
    std::erase(cards_, card);
    card_layout_->removeWidget(card);
    card->hide();
    card->deleteLater();
    if (cards_.empty()) {
        add_card();
    }
    check();
}

QStringList AddGamesDialog::browse(const QString& title) {
    QStringList patterns;
    for (const auto& extension : importable_extensions()) {
        // Matching is case-sensitive on Linux.
        patterns << QStringLiteral("*.%1").arg(qstr(extension))
                 << QStringLiteral("*.%1").arg(qstr(extension).toUpper());
    }
    const auto paths = QFileDialog::getOpenFileNames(
        this, title, last_folder_,
        QStringLiteral("Games (%1);;All files (*)").arg(patterns.join(QLatin1Char(' '))));
    if (!paths.isEmpty()) {
        last_folder_ = QFileInfo(paths.front()).absolutePath();
    }
    return paths;
}

void AddGamesDialog::recognise(
    const QStringList& paths, std::function<void(const GameImportFindings&)> done) {
    if (paths.isEmpty() || worker_ != nullptr) {
        return;
    }
    std::vector<std::filesystem::path> files;
    for (const auto& path : paths) {
        files.emplace_back(path.toStdString());
    }
    notes_->hide();
    auto found = std::make_shared<GameImportFindings>();
    run(
        [this, found, files, options = options_] { *found = recognise_games(files, options, &stop_); },
        [this, found, done = std::move(done)] {
            if (!stop_) {
                done(*found);
            }
            check();
        });
    progress_->setRange(0, 0); // How long is not known.
    status_->setText("Looking at the files…");
}

void AddGamesDialog::look_at(GameImportCard* card, const QStringList& paths) {
    recognise(paths, [this, card, paths](const GameImportFindings& found) {
        auto* target = card;
        for (const auto& game : found.games) {
            if (target == nullptr) {
                const auto unused = std::find_if(cards_.begin(), cards_.end(), [](const auto* other) {
                    return other->empty();
                });
                target = unused != cards_.end() ? *unused : add_card();
            }
            std::exchange(target, nullptr)->set_found(game);
        }
        auto notes = found.notes;
        if (found.games.empty()) {
            if (card != nullptr && paths.size() == 1) {
                // Say so on the card, beside the path.
                GameImportRequest none;
                none.source = paths.front().toStdString();
                none.problem = notes.empty() ? "There is no game here that can be registered."
                                             : lines(std::exchange(notes, {})).toStdString();
                card->set_found(none);
            } else {
                notes.insert(notes.begin(), "No new games were found there.");
            }
        }
        show_notes(notes);
    });
}

void AddGamesDialog::look_for_addons(GameImportCard* card, const QStringList& paths) {
    recognise(paths, [this, card](const GameImportFindings& found) {
        auto addons = found.orphan_addons;
        for (const auto& game : found.games) {
            addons.insert(addons.end(), game.addons.begin(), game.addons.end());
        }
        if (addons.empty()) {
            show_notes({"None of those is an update or DLC."});
            return;
        }
        card->add_addons(addons);
    });
}

void AddGamesDialog::show_notes(const std::vector<std::string>& notes) {
    constexpr std::size_t kMost = 6;
    auto text = lines({notes.begin(), notes.begin() + static_cast<std::ptrdiff_t>(std::min(notes.size(), kMost))});
    if (notes.size() > kMost) {
        text += QStringLiteral("\nand %1 more").arg(notes.size() - kMost);
    }
    notes_->setText(text);
    notes_->setToolTip(lines(notes));
    notes_->setVisible(!notes.empty());
}

std::vector<GameImportCard*> AddGamesDialog::filled_cards() const {
    std::vector<GameImportCard*> filled;
    std::copy_if(cards_.begin(), cards_.end(), std::back_inserter(filled), [](const auto* card) {
        return !card->empty();
    });
    return filled;
}

void AddGamesDialog::check() {
    check_timer_->stop();
    if (worker_ != nullptr) {
        return;
    }
    if (!context_) {
        context_ = std::make_unique<GameImportContext>(options_);
    }
    for (std::size_t i = 0; i < cards_.size(); ++i) {
        cards_[i]->setTitle(QStringLiteral("Game %1").arg(i + 1));
        cards_[i]->clear_status();
    }
    const auto filled = filled_cards();
    std::vector<GameImportRequest> requests;
    for (const auto* card : filled) {
        requests.push_back(card->request());
    }
    const auto plans = context_->plan(requests);
    int problems = 0;
    for (std::size_t i = 0; i < filled.size(); ++i) {
        filled[i]->show_plan(plans[i]);
        problems += plans[i].problems.empty() ? 0 : 1;
    }
    register_->setEnabled(!filled.empty() && problems == 0);
    status_->setText(
        problems > 0 ? QStringLiteral("%1 of %2 games need attention before you can register.")
                           .arg(problems)
                           .arg(filled.size())
        : host_running_ ? QStringLiteral("The host is running and will list new games after you restart it.")
                        : QString());
}

void AddGamesDialog::set_busy(bool busy) {
    scroll_->widget()->setEnabled(!busy);
    move_->setEnabled(!busy);
    register_->setEnabled(!busy);
    cancel_->setEnabled(true);
    cancel_->setText(busy ? "Stop" : "Cancel");
    progress_->setVisible(busy);
    progress_->setRange(0, 1000);
    progress_->setValue(0);
}

void AddGamesDialog::start() {
    check(); // A field may have changed since the last one.
    if (worker_ != nullptr || !register_->isEnabled()) {
        return;
    }
    std::vector<GameImportRequest> requests;
    for (const auto* card : filled_cards()) {
        requests.push_back(card->request());
    }
    auto report = std::make_shared<GameImportReport>();
    run([this, report, requests = std::move(requests), options = options_] {
        int shown = -1;
        QString shown_text;
        try {
            *report = register_games(requests, options, [&](const GameImportProgress& state) {
                const int value = state.bytes_total == 0
                    ? 0
                    : static_cast<int>(1000.0 * static_cast<double>(state.bytes_done)
                                       / static_cast<double>(state.bytes_total));
                const auto text = progress_text(state);
                if (value != shown || text != shown_text) {
                    shown = value;
                    shown_text = text;
                    QMetaObject::invokeMethod(this, [this, value, text] {
                        progress_->setValue(value);
                        if (!stop_) {
                            status_->setText(text);
                        }
                    });
                }
                return !stop_.load();
            });
        } catch (const std::exception& error) {
            report->games.assign(requests.size(), {});
            for (auto& game : report->games) {
                game.message = error.what();
            }
        }
    }, [this, report] { finish(*report); });
    notes_->hide();
    status_->setText("Registering…");
}

void AddGamesDialog::run(std::function<void()> work, std::function<void()> done) {
    stop_ = false;
    set_busy(true);
    worker_ = QThread::create(std::move(work));
    connect(worker_, &QThread::finished, this, [this, done = std::move(done)] {
        worker_->deleteLater();
        worker_ = nullptr;
        set_busy(false);
        done();
    });
    worker_->start();
}

void AddGamesDialog::finish(const GameImportReport& report) {
    context_.reset();
    const auto filled = filled_cards();
    std::vector<std::pair<GameImportCard*, QString>> failed;
    QStringList registered;
    for (std::size_t i = 0; i < filled.size() && i < report.games.size(); ++i) {
        const auto& game = report.games[i];
        if (game.ok) {
            registered << qstr(game.display_name);
            std::erase(cards_, filled[i]);
            card_layout_->removeWidget(filled[i]);
            filled[i]->hide();
            filled[i]->deleteLater();
        } else {
            failed.emplace_back(filled[i], qstr(game.message));
        }
    }
    registered_any_ = registered_any_ || !registered.isEmpty();

    auto text = QStringLiteral("Registered %1 game(s)").arg(registered.size());
    if (!registered.isEmpty()) {
        text += QStringLiteral(":\n• ") + registered.join(QStringLiteral("\n• "));
        if (host_running_) {
            text += QStringLiteral("\n\nRestart the host to list them for players.");
        }
    }
    if (failed.empty()) {
        QMessageBox::information(this, "Add games", text);
        accept();
        return;
    }
    if (cards_.empty()) {
        add_card();
    }
    check();
    // Over the plan, which may no longer show what went wrong.
    for (const auto& [card, message] : failed) {
        card->show_problem(message);
    }
    if (!registered.isEmpty()) {
        QMessageBox::information(this, "Add games", text);
    }
    status_->setText(
        report.cancelled ? QStringLiteral("Stopped. The games still listed were not registered.")
                         : QStringLiteral("The games still listed were not registered."));
}

void AddGamesDialog::reject() {
    if (worker_ == nullptr) {
        QDialog::reject();
        return;
    }
    stop_ = true;
    cancel_->setEnabled(false);
    status_->setText("Stopping…");
}

} // namespace archstreamer::gui

#include "add_games_dialog.moc"
