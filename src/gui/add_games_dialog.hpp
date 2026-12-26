#pragma once

#include "host/catalog/game_import.hpp"

#include <QDialog>
#include <QStringList>

#include <atomic>
#include <functional>
#include <memory>
#include <vector>

class QCheckBox;
class QLabel;
class QProgressBar;
class QPushButton;
class QScrollArea;
class QThread;
class QTimer;
class QVBoxLayout;

namespace archstreamer {
struct GameImportFindings;
}

namespace archstreamer::gui {

class GameImportCard;

/** Registers one or more games from their files: a card each, checked as you type. */
class AddGamesDialog final : public QDialog {
    Q_OBJECT

public:
    AddGamesDialog(GameImportOptions options, bool host_running, QWidget* parent = nullptr);
    ~AddGamesDialog() override;

    bool registered_any() const { return registered_any_; }

public slots:
    /** Cancel, the close button and Escape. While registering, stops that instead. */
    void reject() override;

private:
    GameImportCard* add_card();
    void remove_card(GameImportCard* card);
    QStringList browse(const QString& title);
    /** Look at files or a folder in the background, then call @done here. */
    void recognise(const QStringList& paths, std::function<void(const GameImportFindings&)> done);
    /** Put the games found on cards: @card first, if any, then unused ones, then new ones. */
    void look_at(GameImportCard* card, const QStringList& paths);
    void look_for_addons(GameImportCard* card, const QStringList& paths);
    void show_notes(const std::vector<std::string>& notes);
    /** Run @work on another thread with the dialog busy, then @done here. */
    void run(std::function<void()> work, std::function<void()> done);
    void check();
    void start();
    void finish(const GameImportReport& report);
    void set_busy(bool busy);
    /** Cards with a file chosen; the rest are ignored. */
    std::vector<GameImportCard*> filled_cards() const;

    GameImportOptions options_;
    bool host_running_ = false;
    bool registered_any_ = false;
    std::unique_ptr<GameImportContext> context_;
    std::vector<GameImportCard*> cards_;
    QString last_folder_;

    QScrollArea* scroll_ = nullptr;
    QVBoxLayout* card_layout_ = nullptr;
    QPushButton* add_ = nullptr;
    QPushButton* add_folder_ = nullptr;
    QCheckBox* move_ = nullptr;
    QLabel* notes_ = nullptr;
    QLabel* status_ = nullptr;
    QProgressBar* progress_ = nullptr;
    QPushButton* register_ = nullptr;
    QPushButton* cancel_ = nullptr;
    QTimer* check_timer_ = nullptr;

    QThread* worker_ = nullptr;
    std::atomic<bool> stop_{false};
};

} // namespace archstreamer::gui
