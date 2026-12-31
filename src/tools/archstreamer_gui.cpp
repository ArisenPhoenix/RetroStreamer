#include "main_window.hpp"

#include "client/remoted_keyboard_source.hpp"
#include "gui_logging.hpp"

#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QIcon>
#include <QKeyEvent>
#include <QPixmap>
#include <QProcess>
#include <QTimer>

#include <iostream>

namespace {

QIcon archstreamer_app_icon() {
    // Prefer the embedded Qt resource (works from any cwd).
    const QPixmap from_qrc(QStringLiteral(":/branding/archstreamer-icon-256.png"));
    if (!from_qrc.isNull()) {
        return QIcon(from_qrc);
    }
    // Fallbacks for incomplete builds / tooling.
    const QStringList candidates = {
        QStringLiteral("branding/archstreamer-icon-256.png"),
        QDir(QCoreApplication::applicationDirPath())
            .absoluteFilePath(QStringLiteral("../branding/archstreamer-icon-256.png")),
        QDir(QCoreApplication::applicationDirPath())
            .absoluteFilePath(QStringLiteral("branding/archstreamer-icon-256.png")),
    };
    for (const QString& path : candidates) {
        if (QFile::exists(path)) {
            return QIcon(path);
        }
    }
    return {};
}

/**
 * Wayland shows the icon of the launcher, not of the window. Builds that were updated in
 * place, and accounts that never ran an installer, may have a launcher without one.
 */
void repair_linux_launcher() {
#ifdef __linux__
    const auto program = QCoreApplication::applicationFilePath();
    const auto script = QDir(QCoreApplication::applicationDirPath())
                            .absoluteFilePath(QStringLiteral("../deploy/install_user_branding.py"));
    if (!QFile::exists(QStringLiteral("/.flatpak-info")) && QFile::exists(script)) {
        QProcess repair;
        repair.setProgram(QStringLiteral("python3"));
        repair.setArguments({QStringLiteral("-B"), script, QStringLiteral("--repair"), program});
        repair.setStandardOutputFile(QProcess::nullDevice());
        repair.setStandardErrorFile(QProcess::nullDevice());
        repair.startDetached();
    }
#endif
}

class RemotedKeyboardEventFilter final : public QObject {
public:
    using QObject::QObject;

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        (void)watched;
        if (event->type() != QEvent::KeyPress && event->type() != QEvent::KeyRelease) {
            return false;
        }
        const auto* key_event = static_cast<const QKeyEvent*>(event);
        if (key_event->isAutoRepeat()) {
            return false;
        }
        auto& gui_keys = archstreamer::GuiFocusRemotedKeyboardSource::instance();
        if (const auto* focus = QApplication::focusWidget(); focus != nullptr) {
            if (focus->inherits("QLineEdit") ||
                focus->inherits("QTextEdit") ||
                focus->inherits("QPlainTextEdit") ||
                focus->inherits("QAbstractSpinBox") ||
                focus->inherits("QComboBox")) {
                if (gui_keys.poll_keys() != 0) {
                    gui_keys.set_keys(0);
                }
                return false;
            }
        }
        const auto bit = archstreamer::remoted_key_bit_from_qt_key(key_event->key());
        if (bit == 0) {
            return false;
        }
        auto keys = gui_keys.poll_keys();
        if (event->type() == QEvent::KeyPress) {
            keys |= bit;
        } else {
            keys &= ~bit;
        }
        gui_keys.set_keys(keys);
        return false;
    }
};

} // namespace

int main(int argc, char** argv) {
    std::cout << std::unitbuf;
    std::cerr << std::unitbuf;

    using archstreamer::gui::log_timestamp;
    using archstreamer::gui::mirror_gui_logs_to_stdout;
    using archstreamer::gui::write_to_log_file;
    using archstreamer::gui::gui_log_path;

    write_to_log_file("[" + log_timestamp().toStdString() + "] === archstreamer_gui started ===");
    write_to_log_file("[" + log_timestamp().toStdString() + "] Log file: " + gui_log_path().string());

    // Qt installs a SIGINT handler that calls quit(); keep that. Avoid anything that
    // would run heavy GStreamer teardown on the signal itself.

    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("ArchStreamer"));
    app.setOrganizationName(QStringLiteral("ArchStreamer"));
    // Wayland/GNOME ignore setWindowIcon and resolve the mark via the desktop file.
    app.setDesktopFileName(QStringLiteral("io.github.ArisenPhoenix.ArchStreamer"));
    repair_linux_launcher();
    const QIcon app_icon = archstreamer_app_icon();
    app.setWindowIcon(app_icon);
    RemotedKeyboardEventFilter keyboard_filter;
    app.installEventFilter(&keyboard_filter);
    archstreamer::gui::MainWindow window;
    window.setWindowIcon(app_icon);
    window.show();

    QString session_branch;
    for (int index = 1; index < argc; ++index) {
        const auto arg = QString::fromLocal8Bit(argv[index]);
        if (arg == QLatin1String("--branch") && index + 1 < argc) {
            session_branch = QString::fromLocal8Bit(argv[++index]).trimmed();
            continue;
        }
        if (arg == QLatin1String("--debug-profile") && index + 1 < argc) {
            mirror_gui_logs_to_stdout = true;
            const auto profile = QString::fromLocal8Bit(argv[++index]);
            QTimer::singleShot(0, &window, [&window, profile] {
                window.apply_debug_profile(profile);
            });
            continue;
        }
    }
    if (!session_branch.isEmpty()) {
        window.set_session_update_branch(session_branch);
    }

    return app.exec();
}
