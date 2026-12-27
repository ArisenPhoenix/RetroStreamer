#include "convert_discs_dialog.hpp"

#include <QAbstractItemView>
#include <QComboBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMessageBox>
#include <QMetaObject>
#include <QProgressBar>
#include <QPushButton>
#include <QSignalBlocker>
#include <QStringList>
#include <QTableWidget>
#include <QThread>
#include <QVBoxLayout>

#include <exception>
#include <memory>
#include <utility>

namespace archstreamer::gui {
namespace {

enum Column { kGame, kSystem, kSize, kDisc, kNote, kColumns };

QString qstr(const std::string& value) {
    return QString::fromStdString(value);
}

QString size_text(std::uintmax_t bytes) {
    const auto value = static_cast<double>(bytes);
    return value >= 1e9 ? QStringLiteral("%1 GB").arg(value / 1e9, 0, 'f', 1)
                        : QStringLiteral("%1 MB").arg(value / 1e6, 0, 'f', 0);
}

} // namespace

ConvertDiscsDialog::ConvertDiscsDialog(DiscConvertOptions options, QWidget* parent)
    : QDialog(parent), options_(std::move(options)) {
    setWindowTitle("Optimize discs");
    resize(860, 480);
    auto* root = new QVBoxLayout(this);

    auto* intro = new QLabel(
        "Converts PS1, PS2 and PSP discs to CHD, which holds the same disc in less space. "
        "Games keep their name, art and saves. The originals move to the backups folder; "
        "space is only freed once you delete them there.",
        this);
    intro->setWordWrap(true);
    root->addWidget(intro);

    table_ = new QTableWidget(0, kColumns, this);
    table_->setHorizontalHeaderLabels({"Game", "System", "Size", "Disc", ""});
    table_->setSelectionMode(QAbstractItemView::NoSelection);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->verticalHeader()->setVisible(false);
    table_->horizontalHeader()->setStretchLastSection(true);
    root->addWidget(table_, 1);

    backups_ = new QLabel(this);
    backups_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    backups_->setWordWrap(true);
    root->addWidget(backups_);
    status_ = new QLabel(this);
    status_->setWordWrap(true);
    root->addWidget(status_);
    progress_ = new QProgressBar(this);
    root->addWidget(progress_);

    auto* buttons = new QHBoxLayout();
    tick_all_ = new QPushButton("Select all", this);
    convert_ = new QPushButton("Convert", this);
    close_ = new QPushButton("Close", this);
    for (auto* button : {tick_all_, convert_, close_}) {
        button->setAutoDefault(false);
    }
    buttons->addWidget(tick_all_);
    buttons->addStretch(1);
    buttons->addWidget(convert_);
    buttons->addWidget(close_);
    root->addLayout(buttons);

    connect(table_, &QTableWidget::itemChanged, this, [this] { update_state(); });
    connect(tick_all_, &QPushButton::clicked, this, [this] { tick_all(); });
    connect(convert_, &QPushButton::clicked, this, [this] { start(); });
    connect(close_, &QPushButton::clicked, this, &ConvertDiscsDialog::reject);
    look();
}

ConvertDiscsDialog::~ConvertDiscsDialog() {
    if (worker_ != nullptr) {
        stop_ = true;
        worker_->disconnect(this);
        worker_->wait();
        delete worker_;
    }
}

void ConvertDiscsDialog::run(std::function<void()> work, std::function<void()> done) {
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

void ConvertDiscsDialog::set_busy(bool busy) {
    table_->setEnabled(!busy);
    tick_all_->setEnabled(!busy);
    convert_->setEnabled(false); // update_state() turns it on.
    close_->setEnabled(true);
    close_->setText(busy ? "Stop" : "Close");
    progress_->setVisible(busy);
    progress_->setRange(0, 1000);
    progress_->setValue(0);
}

void ConvertDiscsDialog::look() {
    auto found = std::make_shared<ConvertibleGames>();
    run([found, options = options_] {
        try {
            *found = find_convertible_games(options);
        } catch (const std::exception& error) {
            found->problem = std::string("Could not read the library: ") + error.what();
        }
    }, [this, found] {
        found_ = std::move(*found);
        show_games();
    });
    progress_->setRange(0, 0); // How long is not known.
    close_->setEnabled(false); // It takes a moment, and cannot be stopped.
    status_->setText("Looking for discs…");
}

void ConvertDiscsDialog::show_games() {
    {
        const QSignalBlocker blocker(table_);
        table_->setRowCount(0);
        table_->setRowCount(static_cast<int>(found_.games.size()));
        for (int row = 0; row < table_->rowCount(); ++row) {
            const auto& game = found_.games[static_cast<std::size_t>(row)];
            const bool usable = game.problem.empty() && found_.problem.empty();
            auto* name = new QTableWidgetItem(qstr(game.display_name));
            name->setToolTip(qstr(game.catalog_path.string()));
            name->setFlags(usable ? Qt::ItemIsEnabled | Qt::ItemIsUserCheckable : Qt::NoItemFlags);
            name->setCheckState(Qt::Unchecked);
            table_->setItem(row, kGame, name);
            table_->setItem(row, kSystem, new QTableWidgetItem(qstr(game.system_name)));
            table_->setItem(row, kSize, new QTableWidgetItem(size_text(game.bytes)));
            if (usable && game.kind == DiscKind::Unknown) {
                auto* choice = new QComboBox(table_);
                choice->addItem("CD or DVD?", static_cast<int>(DiscKind::Unknown));
                choice->addItem("CD", static_cast<int>(DiscKind::Cd));
                choice->addItem("DVD", static_cast<int>(DiscKind::Dvd));
                connect(choice, &QComboBox::currentIndexChanged, this, [this] { update_state(); });
                table_->setCellWidget(row, kDisc, choice);
            } else {
                table_->setItem(row, kDisc, new QTableWidgetItem(
                    game.kind == DiscKind::Cd    ? QStringLiteral("CD")
                    : game.system_key == "psp"   ? QStringLiteral("UMD")
                    : game.kind == DiscKind::Dvd ? QStringLiteral("DVD")
                                                 : QString()));
            }
            auto* note = new QTableWidgetItem(
                !game.problem.empty() ? qstr(game.problem)
                : usable && game.kind == DiscKind::Unknown
                    ? QStringLiteral("Small enough for either. Blue-bottomed PS2 discs are CDs.")
                    : QString());
            note->setToolTip(note->text());
            table_->setItem(row, kNote, note);
        }
        table_->resizeColumnsToContents();
    }
    backups_->setText(QStringLiteral("Backups folder: %1 (%2)")
                          .arg(qstr(options_.backup_root.string()), size_text(found_.backup_bytes)));
    update_state();
}

bool ConvertDiscsDialog::ticked(int row) const {
    return table_->item(row, kGame)->checkState() == Qt::Checked;
}

DiscKind ConvertDiscsDialog::kind(int row) const {
    const auto* choice = qobject_cast<QComboBox*>(table_->cellWidget(row, kDisc));
    return choice != nullptr ? static_cast<DiscKind>(choice->currentData().toInt())
                             : found_.games[static_cast<std::size_t>(row)].kind;
}

void ConvertDiscsDialog::update_state() {
    if (worker_ != nullptr) {
        return;
    }
    int count = 0;
    int usable = 0;
    int undecided = 0;
    std::uintmax_t bytes = 0;
    for (int row = 0; row < table_->rowCount(); ++row) {
        usable += table_->item(row, kGame)->flags().testFlag(Qt::ItemIsUserCheckable) ? 1 : 0;
        if (ticked(row)) {
            ++count;
            undecided += kind(row) == DiscKind::Unknown ? 1 : 0;
            bytes += found_.games[static_cast<std::size_t>(row)].bytes;
        }
    }
    tick_all_->setEnabled(usable > 0);
    convert_->setEnabled(count > 0 && undecided == 0);
    status_->setText(
        !found_.problem.empty() ? qstr(found_.problem)
        : found_.games.empty()  ? QStringLiteral("There are no discs left to convert.")
        : undecided > 0 ? QStringLiteral("Choose CD or DVD for the games that ask.")
        : count > 0 ? QStringLiteral("%1 selected, %2.").arg(count).arg(size_text(bytes))
                    : QStringLiteral("Select the games to convert."));
}

void ConvertDiscsDialog::tick_all() {
    {
        const QSignalBlocker blocker(table_);
        for (int row = 0; row < table_->rowCount(); ++row) {
            auto* item = table_->item(row, kGame);
            if (item->flags().testFlag(Qt::ItemIsUserCheckable)) {
                item->setCheckState(Qt::Checked);
            }
        }
    }
    table_->viewport()->update();
    update_state();
}

void ConvertDiscsDialog::start() {
    std::vector<ConvertibleGame> games;
    for (int row = 0; row < table_->rowCount(); ++row) {
        if (ticked(row)) {
            games.push_back(found_.games[static_cast<std::size_t>(row)]);
            games.back().kind = kind(row);
        }
    }
    if (worker_ != nullptr || games.empty()) {
        return;
    }
    auto report = std::make_shared<DiscConvertReport>();
    run([this, report, games = std::move(games), options = options_] {
        int shown = -1;
        QString shown_text;
        try {
            *report = convert_games(games, options, [&](const DiscConvertProgress& state) {
                const int value = static_cast<int>(1000.0 * state.done);
                const auto text = QStringLiteral("%1: %2…").arg(qstr(state.current), qstr(state.step));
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
            report->games.assign(games.size(), {});
            for (std::size_t i = 0; i < games.size(); ++i) {
                report->games[i].display_name = games[i].display_name;
                report->games[i].message = error.what();
            }
        }
    }, [this, report] { finish(*report); });
    status_->setText("Converting…");
}

void ConvertDiscsDialog::finish(const DiscConvertReport& report) {
    QStringList converted;
    QStringList failed;
    std::uintmax_t before = 0;
    std::uintmax_t after = 0;
    for (const auto& game : report.games) {
        if (game.ok) {
            before += game.bytes_before;
            after += game.bytes_after;
            converted << QStringLiteral("• %1: %2 → %3")
                             .arg(qstr(game.display_name), size_text(game.bytes_before),
                                  size_text(game.bytes_after));
        } else {
            failed << QStringLiteral("• %1: %2").arg(qstr(game.display_name), qstr(game.message));
        }
    }
    converted_any_ = converted_any_ || !converted.isEmpty();

    QStringList text;
    if (!converted.isEmpty()) {
        text << QStringLiteral("Converted %1 game(s), %2 smaller:\n%3")
                    .arg(converted.size())
                    .arg(size_text(before - after), converted.join(QLatin1Char('\n')))
             << QStringLiteral("The originals are in %1. Delete them once you have tried the games.")
                    .arg(qstr(options_.backup_root.string()))
             << QStringLiteral("Steam shortcuts to these games still name the old files. "
                               "Run Steam ROM Manager again to update them.");
    }
    if (!failed.isEmpty()) {
        text << QStringLiteral("Not converted:\n%1").arg(failed.join(QLatin1Char('\n')));
    }
    if (failed.isEmpty() || report.cancelled) {
        QMessageBox::information(this, "Optimize discs", text.join(QStringLiteral("\n\n")));
    } else {
        QMessageBox::warning(this, "Optimize discs", text.join(QStringLiteral("\n\n")));
    }
    look();
}

void ConvertDiscsDialog::reject() {
    if (worker_ == nullptr) {
        QDialog::reject();
        return;
    }
    stop_ = true;
    close_->setEnabled(false);
    status_->setText("Stopping…");
}

} // namespace archstreamer::gui
