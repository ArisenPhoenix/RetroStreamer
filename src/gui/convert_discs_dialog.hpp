#pragma once

#include "host/catalog/disc_convert.hpp"

#include <QDialog>

#include <atomic>
#include <functional>
#include <vector>

class QLabel;
class QProgressBar;
class QPushButton;
class QTableWidget;
class QThread;

namespace archstreamer::gui {

/** Lists the games whose discs can become .chd files, and converts the ticked ones. */
class ConvertDiscsDialog final : public QDialog {
    Q_OBJECT

public:
    explicit ConvertDiscsDialog(DiscConvertOptions options, QWidget* parent = nullptr);
    ~ConvertDiscsDialog() override;

    bool converted_any() const { return converted_any_; }

public slots:
    /** Close, the close button and Escape. While converting, stops that instead. */
    void reject() override;

private:
    /** Run @work on another thread with the dialog busy, then @done here. */
    void run(std::function<void()> work, std::function<void()> done);
    void look();
    void show_games();
    void update_state();
    void tick_all();
    void start();
    void finish(const DiscConvertReport& report);
    void set_busy(bool busy);
    bool ticked(int row) const;
    DiscKind kind(int row) const;

    DiscConvertOptions options_;
    ConvertibleGames found_;
    bool converted_any_ = false;

    QTableWidget* table_ = nullptr;
    QLabel* backups_ = nullptr;
    QLabel* status_ = nullptr;
    QProgressBar* progress_ = nullptr;
    QPushButton* tick_all_ = nullptr;
    QPushButton* convert_ = nullptr;
    QPushButton* close_ = nullptr;

    QThread* worker_ = nullptr;
    std::atomic<bool> stop_{false};
};

} // namespace archstreamer::gui
