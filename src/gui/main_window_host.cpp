#include "main_window.hpp"

#include "gui_logging.hpp"
#include "gui_util.hpp"
#include "game_picker_widget.hpp"
#include "host_search_dialog.hpp"
#include "common/catalog_paths.hpp"
#include "common/catalog_presenter.hpp"
#include "common/addresses.hpp"
#include "common/discovery.hpp"
#include "common/game_assets.hpp"
#include "common/platform/paths.hpp"
#include "common/steam_art_import.hpp"
#include "client/client_media_playback.hpp"
#include "client/game_filter.hpp"
#include "client/audio_playback_device.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMetaObject>
#include <QPlainTextEdit>
#include <QPixmapCache>
#include <QProcess>
#include <QPushButton>
#include <QSettings>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>
#include <QFileInfo>
#include <QDir>
#include <QCoreApplication>

#include <chrono>
#include <exception>
#include <fstream>
#include <iostream>
#include <optional>
#include <thread>
#include <utility>
#ifdef ARCHSTREAMER_HAS_HOST
#include "gui_host_runner.hpp"
#include "host/emulators/emulator_orphan_reaper.hpp"
#include "host/catalog/game_catalog_scanner.hpp"
#include "host/gpu/gpu_select.hpp"
#include "host/admin/host_app_config.hpp"
#include "host/contracts/media.hpp"
#include "host/emulators/save_profile.hpp"
#include "host/emulators/standalone_emulator.hpp"
#endif

#if defined(ARCHSTREAMER_HAS_HOST) && defined(Q_OS_LINUX)
#include <sys/prctl.h>
#include <csignal>
#include <unistd.h>
#endif


namespace archstreamer::gui {

#ifdef ARCHSTREAMER_HAS_HOST

namespace {

/**
 * Make host_runner exit with us even when the GUI never gets to run
 * `stop_host()` — SIGTERM from a stray pkill, SIGKILL, or a crash. Without
 * this the child is reparented to init and keeps the control port bound, so
 * the next Start Host cannot bind and dies immediately.
 *
 * Under Flatpak the child is flatpak-spawn rather than host_runner itself, so
 * this only reaches the wrapper; the Start Host reclaim below is the backstop.
 */
void bind_host_process_lifetime([[maybe_unused]] QProcess* process) {
#if defined(Q_OS_LINUX)
    const auto owner = ::getpid();
    // Runs in the child between fork() and exec(); PR_SET_PDEATHSIG survives exec.
    process->setChildProcessModifier([owner] {
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
        // pdeathsig only fires on a *later* parent death, so close the window
        // where the GUI already died while we were forking.
        if (::getppid() != owner) {
            ::_exit(1);
        }
    });
#endif
}

/**
 * How long a stopping host may take before it is killed. It gives an emulator up
 * to about ten seconds to quit, then copies Switch saves.
 */
#if defined(Q_OS_WIN)
// QProcess::terminate() cannot reach a console program, so waiting gains nothing.
constexpr std::chrono::milliseconds HostStopGrace{400};
#else
constexpr std::chrono::milliseconds HostStopGrace{30'000};
#endif

} // namespace

QWidget* MainWindow::build_host_tab() {
    auto* page = new QWidget(this);
    auto* root = new QHBoxLayout(page);

    auto* form_box = new QGroupBox("Host Runner", page);
    auto* form = new QFormLayout(form_box);

    host_control_port_ = new QSpinBox(form_box);
    host_control_port_->setRange(1, 65535);
    host_control_port_->setValue(45555);
    host_input_port_ = new QSpinBox(form_box);
    host_input_port_->setRange(1, 65535);
    host_input_port_->setValue(DefaultInputPort);
    host_video_port_ = new QSpinBox(form_box);
    host_video_port_->setRange(1, 65535);
    host_video_port_->setValue(DefaultVideoPort);
    host_audio_port_ = new QSpinBox(form_box);
    host_audio_port_->setRange(1, 65535);
    host_audio_port_->setValue(DefaultAudioPort);
    host_clients_ = new QSpinBox(form_box);
    host_clients_->setRange(2, static_cast<int>(MaxConcurrentSessionSlots));
    host_clients_->setValue(static_cast<int>(MaxConcurrentSessionSlots));
    host_clients_->setToolTip(
        "Max concurrent singleplayer sessions (each client gets its own emulator/stream). "
        "Also the Multiplayer lobby size when using Multiplayer mode.");
    host_player_reconnect_timeout_ = new QSpinBox(form_box);
    host_player_reconnect_timeout_->setRange(1, 3600);
    host_player_reconnect_timeout_->setValue(60);
    host_player_reconnect_timeout_->setSuffix(" s");
    host_player_reconnect_timeout_->setToolTip(
        "How long a disconnected player can rejoin before their active session is ended.");
    host_role_ = new QComboBox(form_box);
    // Viewer first: LAN remote play is the default host path (not seated).
    host_role_->addItem("Viewer", QStringLiteral("viewer"));
    host_role_->addItem("Player", QStringLiteral("player"));
    host_role_->setCurrentIndex(0);
    host_mode_ = new QComboBox(form_box);
    host_mode_->addItems({"Singleplayer", "Multiplayer"});
    host_bridge_controller_ = new QComboBox(form_box);
    host_video_ = new QCheckBox("Stream video", form_box);
    host_video_->setChecked(true);
    host_audio_ = new QCheckBox("Stream audio", form_box);
    host_audio_->setChecked(true);
    host_local_media_ = new QCheckBox("Watch stream locally", form_box);
    host_local_media_->setChecked(false);
    host_local_media_->setToolTip(
        "Receive the host loopback RTP stream (same feed remotes get). "
        "Can be toggled while the host is running. "
        "With Stream audio on, game audio is routed to a silent null sink — "
        "enable this to hear it on the host.");
    host_audio_->setToolTip(
        "Capture RetroArch audio for remotes. Uses a dedicated null sink so the "
        "host speakers stay quiet unless Watch stream locally is enabled.");
    host_advertise_ = new QCheckBox("Advertise on LAN", form_box);
    host_advertise_->setChecked(true);

    form->addRow("Control port", host_control_port_);
    form->addRow("Input port", host_input_port_);
    form->addRow("Video port", host_video_port_);
    form->addRow("Audio port", host_audio_port_);
    form->addRow("Max clients", host_clients_);
    form->addRow("Player rejoin wait", host_player_reconnect_timeout_);
    form->addRow("Host role", host_role_);
    form->addRow("Mode", host_mode_);
    form->addRow("Bridge controller", host_bridge_controller_);
    form->addRow("", host_video_);
    form->addRow("", host_audio_);
    form->addRow("", host_local_media_);
    form->addRow("", host_advertise_);

    auto* start = new QPushButton("Start Host", page);
    auto* stop = new QPushButton("Stop Host", page);
    auto* load_games = new QPushButton("Load Games", page);
    auto* refresh_host_controllers_button = new QPushButton("Refresh Controllers", page);
    host_status_ = new QLabel("Host stopped", page);
    host_game_picker_ = new archstreamer::gui::GamePickerWidget(page);
    host_game_picker_->setArtRoot(art_root_path());
    refresh_recent_settings_keys();
    connect(host_game_picker_, &archstreamer::gui::GamePickerWidget::selectionChanged, this, [this] {
        if (host_game_picker_->hasSelection()) {
            persisted_host_game_id_ =
                QString::fromStdString(*host_game_picker_->selectedGameId());
        }
        persist_settings_if_idle();
    });
    connect(start, &QPushButton::clicked, this, [this] {
        remember_session_tab(QStringLiteral("host"));
        start_host();
    });
    connect(stop, &QPushButton::clicked, this, [this] {
        // Without this the click is a silent no-op against a host_runner an
        // earlier GUI left behind on this window's control port.
        if (!host_running()) {
            reclaim_matching_host_runners();
            if (host_stopping()) {
                return;
            }
        }
        stop_host();
    });
    connect(load_games, &QPushButton::clicked, this, [this] {
        load_host_games();
    });
    connect(refresh_host_controllers_button, &QPushButton::clicked, this, [this] {
        refresh_host_controllers();
    });
    connect(host_video_port_, qOverload<int>(&QSpinBox::valueChanged), this, [this](int) {
        persist_settings_if_idle();
    });
    connect(host_audio_port_, qOverload<int>(&QSpinBox::valueChanged), this, [this](int) {
        persist_settings_if_idle();
    });
    connect(host_clients_, qOverload<int>(&QSpinBox::valueChanged), this, [this](int) {
        persist_settings_if_idle();
    });
    connect(
        host_player_reconnect_timeout_,
        qOverload<int>(&QSpinBox::valueChanged),
        this,
        [this](int) { persist_settings_if_idle(); });
    connect(host_role_, &QComboBox::currentIndexChanged, this, [this] {
        sync_host_role_and_bridge();
        persist_settings_if_idle();
    });
    connect(host_mode_, &QComboBox::currentIndexChanged, this, [this](int) {
        persist_settings_if_idle();
    });
    connect(host_local_media_, &QCheckBox::toggled, this, [this](bool) {
        sync_host_local_media();
        persist_settings_if_idle();
    });
    connect(host_video_, &QCheckBox::toggled, this, [this](bool) {
        if (!host_video_->isChecked() && !host_audio_->isChecked()) {
            stop_host_local_media();
        } else {
            sync_host_local_media();
        }
        persist_settings_if_idle();
    });
    connect(host_audio_, &QCheckBox::toggled, this, [this](bool) {
        if (!host_video_->isChecked() && !host_audio_->isChecked()) {
            stop_host_local_media();
        } else {
            sync_host_local_media();
        }
        persist_settings_if_idle();
    });
    connect(host_bridge_controller_, &QComboBox::currentIndexChanged, this, [this] {
        if (syncing_host_role_) {
            return;
        }
        // Do not silently flip Viewer → Player; local bridge is opt-in via Host role.
        if (host_role_is_viewer(host_role_) && host_bridge_controller_->currentData().toInt() >= 0) {
            syncing_host_role_ = true;
            host_bridge_controller_->setCurrentIndex(0);
            syncing_host_role_ = false;
            append_log(
                host_log_,
                "Bridge controller needs Host role Player. Staying on Viewer (bridge cleared).");
        }
        persist_settings_if_idle();
    });
    connect(host_control_port_, qOverload<int>(&QSpinBox::valueChanged), this, [this](int value) {
        client_port_->setValue(value);
        persist_settings_if_idle();
    });
    connect(host_input_port_, qOverload<int>(&QSpinBox::valueChanged), this, [this](int value) {
        client_input_port_->setValue(value);
        persist_settings_if_idle();
    });
    connect(host_advertise_, &QCheckBox::toggled, this, [this](bool checked) {
        // Only broadcast while a host session is actually running; otherwise this
        // machine shows up in other clients' host lists as a fake peer.
        if (checked && host_running()) {
            sync_host_advertise(true);
        } else {
            sync_host_advertise(false);
            if (checked) {
                append_log(host_log_, "Advertise armed — broadcasting starts when Host is running.");
            }
        }
        persist_settings_if_idle();
    });

    host_advertise_timer_ = new QTimer(page);
    host_advertise_timer_->setInterval(2000);
    connect(host_advertise_timer_, &QTimer::timeout, this, [this] {
        advertise_host();
    });
    auto* left = new QVBoxLayout();
    left->addWidget(form_box);
    left->addWidget(host_status_);
    left->addWidget(new QLabel("Game", page));
    left->addWidget(host_game_picker_);
    left->addWidget(load_games);
    left->addWidget(refresh_host_controllers_button);
    auto* actions = new QHBoxLayout();
    actions->addWidget(start);
    actions->addWidget(stop);
    left->addLayout(actions);
    left->addStretch();

    host_log_ = new QPlainTextEdit(page);
    host_log_->setObjectName("hostLog");
    host_log_->setReadOnly(true);
    root->addLayout(left, 1);
    root->addWidget(host_log_, 2);
    refresh_host_controllers();
    // load_host_games() runs after load_persisted_settings() so lastGameId applies.
    return page;
}

void MainWindow::refresh_host_controllers() {
    const auto previous = host_bridge_controller_->currentData().toInt();
    host_bridge_controller_->clear();
    host_bridge_controller_->addItem("None", -1);
    try {
        const auto devices = client_app_.list_controllers();
        for (std::size_t index = 0; index < devices.size(); ++index) {
            host_bridge_controller_->addItem(
                QString::fromStdString(std::to_string(index) + ": " + devices[index].name),
                static_cast<int>(index));
        }
        auto restored = false;
        for (int row = 0; row < host_bridge_controller_->count(); ++row) {
            if (host_bridge_controller_->itemData(row).toInt() == previous) {
                host_bridge_controller_->setCurrentIndex(row);
                restored = true;
                break;
            }
        }
        if (!restored) {
            host_bridge_controller_->setCurrentIndex(0);
        }
        append_log(host_log_, QString("Detected %1 host controller(s).").arg(devices.size()));
        if (host_bridge_controller_->currentData().toInt() < 0) {
            append_log(host_log_, "Bridge controller left at None (choose one for Host Player).");
        }
        sync_host_role_and_bridge();
    } catch (const std::exception& error) {
        append_log(host_log_, QString("Host controller scan failed: %1").arg(error.what()), GuiLogLevel::Quiet);
    }
}

void MainWindow::sync_host_role_and_bridge() {
    if (syncing_host_role_ || host_role_ == nullptr || host_bridge_controller_ == nullptr) {
        return;
    }
    syncing_host_role_ = true;
    if (host_role_is_viewer(host_role_) && host_bridge_controller_->currentData().toInt() >= 0) {
        host_bridge_controller_->setCurrentIndex(0);
        append_log(host_log_, "Host Viewer selected; bridge controller cleared to None.");
    }
    // Viewer = dedicated stream host (capture on). Player = local play on the real display.
    if (host_video_ != nullptr && host_audio_ != nullptr && host_local_media_ != nullptr) {
        if (host_role_is_viewer(host_role_)) {
            host_video_->setChecked(true);
            host_audio_->setChecked(true);
        } else {
            host_video_->setChecked(false);
            host_audio_->setChecked(false);
            host_local_media_->setChecked(false);
            append_log(
                host_log_,
                "Host Player: Stream video/audio off so RetroArch stays on this screen. "
                "Use Host Viewer to stream to a same-machine or remote client.");
        }
    }
    syncing_host_role_ = false;
}

void MainWindow::sync_host_advertise(bool enabled) {
    if (enabled) {
        if (!host_announcer_) {
            try {
                host_announcer_ = std::make_unique<archstreamer::HostDiscoveryAnnouncer>(
                    archstreamer::HostAnnouncement{
                        profile_host_name(),
                        static_cast<std::uint16_t>(host_control_port_->value()),
                        static_cast<std::uint16_t>(host_input_port_->value()),
                    });
            } catch (const std::exception& error) {
                append_log(host_log_, QString("Advertise failed: %1").arg(error.what()), GuiLogLevel::Quiet);
                host_advertise_->setChecked(false);
                return;
            }
        }
        host_advertise_timer_->start();
        advertise_host();
        append_log(host_log_, "LAN advertise on UDP 45550 (broadcast + unicast probe replies).");
    } else {
        host_advertise_timer_->stop();
        host_announcer_.reset();
        append_log(host_log_, "LAN advertise stopped.");
    }
}

void MainWindow::advertise_host() {
    if (!host_announcer_) {
        return;
    }
    try {
        host_announcer_->set_announcement(archstreamer::HostAnnouncement{
            profile_host_name(),
            static_cast<std::uint16_t>(host_control_port_->value()),
            static_cast<std::uint16_t>(host_input_port_->value()),
        });
        host_announcer_->advertise();
    } catch (const std::exception& error) {
        append_log(host_log_, QString("Advertise error: %1 (check firewall UDP 45550)").arg(error.what()), GuiLogLevel::Quiet);
    }
}

void MainWindow::load_host_games() {
    try {
        const auto rom_root = rom_root_path();
        const auto meta_root = meta_root_path();
        if (!std::filesystem::exists(rom_root)) {
            host_game_picker_->setCatalog({});
            host_status_->setText("Host stopped; ROM root missing");
            append_log(
                host_log_,
                QString("Load games failed: ROM root does not exist or is not visible "
                        "to this app: %1"
                        " (Flatpak may need: flatpak override --user "
                        "--filesystem=<parent>:ro io.github.ArisenPhoenix.ArchStreamer)")
                    .arg(QString::fromStdString(rom_root.string())),
                GuiLogLevel::Quiet);
            return;
        }
        std::vector<archstreamer::CatalogScanIssue> scan_issues;
        const auto catalog = archstreamer::scan_game_catalog(
            rom_root,
            archstreamer::LibretroCoreRegistry::ubuntu_defaults(),
            meta_root,
            &scan_issues);
        const auto list = catalog.list();
        host_game_picker_->setCatalog(list);
        if (!list.games.empty()) {
            if (!persisted_host_game_id_.isEmpty()) {
                host_game_picker_->setSelectedGameId(persisted_host_game_id_.toStdString());
            }
            if (!host_game_picker_->hasSelection()) {
                host_game_picker_->setSelectedGameId(list.games.front().id);
                persisted_host_game_id_ =
                    QString::fromStdString(list.games.front().id);
            }
        }
        if (scan_issues.empty()) {
            host_status_->setText(QString("Host stopped; %1 game(s) loaded").arg(list.games.size()));
        } else {
            host_status_->setText(
                QString("Host stopped; %1 game(s) loaded, %2 locked")
                    .arg(list.games.size())
                    .arg(scan_issues.size()));
        }
        append_log(host_log_, QString("Loaded %1 host game(s).").arg(list.games.size()));
        for (const auto& issue : scan_issues) {
            QString prefix;
            switch (issue.kind) {
            case archstreamer::CatalogScanIssueKind::MissingMeta:
                prefix = QStringLiteral("[catalog] locked (missing Meta)");
                break;
            case archstreamer::CatalogScanIssueKind::StemMismatch:
                prefix = QStringLiteral("[catalog] locked (stem mismatch)");
                break;
            case archstreamer::CatalogScanIssueKind::InvalidM3m:
                prefix = QStringLiteral("[catalog] locked (invalid .m3m)");
                break;
            }
            append_log(
                host_log_,
                QString("%1: %2\n  %3")
                    .arg(prefix)
                    .arg(QString::fromStdString(issue.message))
                    .arg(QString::fromStdString(issue.content_path.string())),
                GuiLogLevel::Quiet);
        }
        if (!scan_issues.empty()) {
            append_log(
                host_log_,
                QString("%1 title(s) locked until Meta exists, ROM stem matches "
                        "display_name / version (bare title, or \"Title (1.1)\" for labeled builds), "
                        "and any .m3m has TITLE_ID / ROM / PATCH_TITLE_ID / BASE "
                        "(TEXTURE_PACK is optional).")
                    .arg(scan_issues.size()),
                GuiLogLevel::Quiet);
        }
        if (list.games.empty()) {
            append_log(
                host_log_,
                QString("No playable titles under %1 (need matching libretro cores "
                        "visible to this app, or Ryujinx/Yuzu for Switch"
                        "%2).")
                    .arg(QString::fromStdString(rom_root.string()))
                    .arg(scan_issues.empty()
                             ? QString()
                             : QStringLiteral("; %1 locked by Meta/stem policy")
                                   .arg(scan_issues.size())),
                GuiLogLevel::Quiet);
        }
        if (archstreamer::ryujinx_runtime_available()) {
            if (const auto ryu = archstreamer::resolve_ryujinx(); ryu.has_value()) {
                append_log(
                    host_log_,
                    QString("Switch runtime: Ryujinx (%1) — preferred for Link/LDN")
                        .arg(QString::fromStdString(ryu->path.string())));
            }
        } else if (archstreamer::yuzu_runtime_available()) {
            append_log(
                host_log_,
                QString("Switch runtime: Yuzu (fallback). Install Ryujinx for Local Wireless Link."),
                GuiLogLevel::Quiet);
            append_log(
                host_log_,
                QString::fromStdString(archstreamer::ryujinx_unavailable_message()),
                GuiLogLevel::Quiet);
        } else {
            append_log(
                host_log_,
                QString::fromStdString(archstreamer::switch_runtime_unavailable_message()),
                GuiLogLevel::Quiet);
        }
    } catch (const std::exception& error) {
        host_game_picker_->setCatalog({});
        host_status_->setText("Host stopped; game load failed");
        append_log(host_log_, QString("Load games failed: %1").arg(error.what()), GuiLogLevel::Quiet);
    }
}

/**
 * Adopt only a host_runner that is this window's own leftover: same control port,
 * no conflicting GPU, and no live GUI supervising it. Anything else — a second
 * window's host, another GPU, another port — is reported and left running. One
 * whose GUI has closed is already stopping, so wait for it instead.
 *
 * Returns false when our control port is taken by something we may not stop, so
 * Start Host can refuse instead of launching a process that cannot bind.
 */
bool MainWindow::reclaim_matching_host_runners() {
    const int owned =
        host_process_ != nullptr ? static_cast<int>(host_process_->processId()) : 0;
    const auto running = list_host_runner_processes(owned);
    if (running.empty()) {
        return true;
    }

    const int our_port = host_control_port_->value();
    const int our_input_port = host_input_port_->value();
    const auto our_gpu = selected_encode_gpu_id();

    bool port_is_free = true;
    for (const auto& proc : running) {
        const bool same_port = proc.control_port == our_port;
        const bool same_input_port = proc.input_port == 0 || proc.input_port == our_input_port;
        // An unnamed GPU on either side proves nothing; only a stated
        // difference marks the process as somebody else's host.
        const bool other_gpu =
            !proc.gpu.empty() && !our_gpu.empty() && proc.gpu != our_gpu;
        // A second window with these same settings looks identical on port and
        // GPU alone, so matching those would let us kill a host that is still
        // owned and streaming. Only an unsupervised one is a leftover.
        const bool supervised = proc.owner_gui_pid != 0;

        if (same_port && same_input_port && !other_gpu && !supervised) {
            adopted_host_runner_pid_ = proc.pid;
            if (proc.owner_gui_exited) {
                stop_host();
                continue;
            }
            client_port_->setValue(host_control_port_->value());
            client_input_port_->setValue(host_input_port_->value());
            host_status_->setText(QString("Host running on port %1").arg(host_control_port_->value()));
            if (host_advertise_ != nullptr && host_advertise_->isChecked()) {
                sync_host_advertise(true);
            }
            append_log(
                host_log_,
                QString("Adopted existing host_runner (PID %1) on control port %2. "
                        "Stop Host or closing this GUI will stop it.")
                    .arg(proc.pid)
                    .arg(proc.control_port));
            continue;
        }

        // Not ours to stop: another GUI still owns it, or it runs on a different
        // port or GPU. Report it and leave it running.
        QString note = QString("Another host_runner is running (PID %1").arg(proc.pid);
        if (proc.control_port > 0) {
            note += QString(", control port %1").arg(proc.control_port);
        }
        if (proc.input_port > 0) {
            note += QString(", input port %1").arg(proc.input_port);
        }
        if (!proc.gpu.empty()) {
            note += QString(", gpu %1").arg(QString::fromStdString(proc.gpu));
        }
        if (supervised) {
            note += QString(", owned by ArchStreamer GUI %1").arg(proc.owner_gui_pid);
        }
        note += QStringLiteral(")");
        if (same_port && same_input_port) {
            port_is_free = false;
            note += supervised
                ? QString(" and that window is using control port %1. Left alone — stop the "
                          "host from that window, or give this one another control port.")
                      .arg(our_port)
                : QString(" and it holds control port %1, which this window also wants. "
                          "Left alone — stop it yourself or choose another control port.")
                      .arg(our_port);
        } else {
            note += QStringLiteral(" — not this window's host, left alone.");
        }
        append_log(host_log_, note, GuiLogLevel::Quiet);
    }
    return port_is_free;
}

bool MainWindow::host_stopping() const {
    return host_stop_timer_ != nullptr && host_stop_timer_->isActive();
}

bool MainWindow::host_running() const {
    return adopted_host_runner_pid_ > 0 ||
        (host_process_ != nullptr && host_process_->state() != QProcess::NotRunning);
}

void MainWindow::consume_host_process_text(const QString& text) {
    const auto trimmed = text.trimmed();
    if (trimmed.isEmpty()) {
        return;
    }
    for (const auto& line : trimmed.split('\n')) {
        append_host_process_log(host_log_, line);
    }
}

void MainWindow::start_host_file_log_tail(const std::filesystem::path& path) {
    active_host_file_log_ = path;
    active_host_file_log_offset_ = 0;
    host_file_log_tail_buffer_.clear();
    if (host_file_log_tail_timer_ == nullptr) {
        host_file_log_tail_timer_ = new QTimer(this);
        connect(host_file_log_tail_timer_, &QTimer::timeout, this, [this] {
            poll_host_file_log();
        });
    }
    host_file_log_tail_timer_->start(250);
}

void MainWindow::stop_host_file_log_tail() {
    if (host_file_log_tail_timer_ != nullptr) {
        host_file_log_tail_timer_->stop();
    }
    active_host_file_log_.clear();
    active_host_file_log_offset_ = 0;
    if (!host_file_log_tail_buffer_.trimmed().isEmpty()) {
        consume_host_process_text(host_file_log_tail_buffer_);
    }
    host_file_log_tail_buffer_.clear();
}

void MainWindow::poll_host_file_log() {
    if (active_host_file_log_.empty()) {
        return;
    }
    std::error_code ec;
    const auto size = std::filesystem::file_size(active_host_file_log_, ec);
    if (ec) {
        return;
    }
    if (size < active_host_file_log_offset_) {
        active_host_file_log_offset_ = 0;
    }
    if (size == active_host_file_log_offset_) {
        return;
    }

    std::ifstream file(active_host_file_log_, std::ios::binary);
    if (!file) {
        return;
    }
    file.seekg(static_cast<std::streamoff>(active_host_file_log_offset_));
    std::string chunk(
        static_cast<std::size_t>(size - active_host_file_log_offset_),
        '\0');
    file.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    const auto read = file.gcount();
    if (read <= 0) {
        return;
    }
    active_host_file_log_offset_ += static_cast<std::uintmax_t>(read);
    chunk.resize(static_cast<std::size_t>(read));
    host_file_log_tail_buffer_ +=
        QString::fromLocal8Bit(chunk.data(), static_cast<int>(chunk.size()));
    const bool has_complete_tail =
        host_file_log_tail_buffer_.endsWith('\n') || host_file_log_tail_buffer_.endsWith('\r');
    auto lines = host_file_log_tail_buffer_.split('\n');
    if (!has_complete_tail && !lines.isEmpty()) {
        host_file_log_tail_buffer_ = lines.takeLast();
    } else {
        host_file_log_tail_buffer_.clear();
    }
    for (const auto& line : lines) {
        consume_host_process_text(line);
    }
}

void MainWindow::start_host() {
    const auto start_once_stopped = [this] {
        start_host_after_stop_ = true;
        host_status_->setText("Host starting once the previous one has stopped");
        append_log(host_log_, "The previous host is still saving; starting once it has stopped.");
    };
    if (host_stopping()) {
        start_once_stopped();
        return;
    }
    if (host_running()) {
        append_log(host_log_, "Host is already running.");
        return;
    }
    // A leftover on our control port would make the new process fail to bind and
    // exit at once, so clear ours first and refuse when the port is someone else's.
    if (!reclaim_matching_host_runners()) {
        host_status_->setText("Host not started");
        return;
    }
    if (host_stopping()) {
        start_once_stopped();
        return;
    }
    if (adopted_host_runner_pid_ > 0) {
        return;
    }

    if (host_process_ == nullptr) {
        host_process_ = new QProcess(this);
        bind_host_process_lifetime(host_process_);
        connect(host_process_, &QProcess::readyReadStandardOutput, this, [this] {
            consume_host_process_text(QString::fromLocal8Bit(host_process_->readAllStandardOutput()));
        });
        connect(host_process_, &QProcess::readyReadStandardError, this, [this] {
            consume_host_process_text(QString::fromLocal8Bit(host_process_->readAllStandardError()));
        });
        connect(host_process_, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
            // Drain buffered output that often arrives only as the process dies
            // (flatpak-spawn / distrobox wrappers).
            const auto flush_text = [this](const QByteArray& bytes) {
                consume_host_process_text(QString::fromLocal8Bit(bytes));
            };
            flush_text(host_process_->readAllStandardOutput());
            flush_text(host_process_->readAllStandardError());
            poll_host_file_log();
            stop_host_file_log_tail();
            stop_host_local_media();
            sync_host_advertise(false);
            host_status_->setText("Host stopped");
            append_log(host_log_, QString("Host exited: code=%1 status=%2")
                .arg(code)
                .arg(status == QProcess::NormalExit ? "normal" : "crashed"), GuiLogLevel::Quiet);
            finish_host_stop();
        });
    }

    const auto bridge_index = host_bridge_controller_->currentData().toInt();
    if (!host_role_is_viewer(host_role_) && bridge_index < 0) {
        host_status_->setText("Host not started");
        append_log(host_log_, "Host role is Player, but no bridge controller is selected.");
        append_log(host_log_, "Select a controller or change Host role to Viewer.");
        return;
    }
    if (host_role_is_viewer(host_role_) && bridge_index >= 0) {
        host_status_->setText("Host not started");
        append_log(host_log_, "Host role is Viewer, but a bridge controller is selected.");
        append_log(host_log_, "Select None for bridge controller or change Host role to Player.");
        return;
    }
    if (!host_role_is_viewer(host_role_) && !host_game_picker_->hasSelection()) {
        append_log(host_log_, "Host Player needs a game selected (used when auto-starting a local seat).");
        return;
    }
    // Viewer hosts are a persistent lobby: clients pick the game. No host game required.

    const auto save_root = save_root_path();
    if (!std::filesystem::is_directory(save_root)) {
        host_status_->setText("Host not started; save root missing");
        QString message = QStringLiteral(
            "Game Saves Root does not exist or is not visible to this app: %1")
                              .arg(QString::fromStdString(save_root.string()));
        if (running_inside_flatpak()) {
            message += QStringLiteral(
                " (Flatpak: create it under home, or grant access with "
                "flatpak override --user --filesystem=<path>:rw "
                "io.github.ArisenPhoenix.ArchStreamer)");
        } else {
            message += QStringLiteral(
                " — create it on the Paths tab (Create) or choose another directory.");
        }
        append_log(host_log_, message, GuiLogLevel::Quiet);
        return;
    }
    // Valid path the host will use: keep the field and QSettings in sync.
    persist_valid_save_root(save_root);

    QStringList args;
    {
        archstreamer::HostAppConfig host_cfg;
        host_cfg.game.rom_root = rom_root_path();
        host_cfg.game.meta_root = meta_root_path();
        host_cfg.game.art_root = art_root_path();
        host_cfg.save_root = save_root;
        host_cfg.log_root = log_root_path();
        host_cfg.host_name = profile_host_name();
        host_cfg.control_port = static_cast<std::uint16_t>(host_control_port_->value());
        host_cfg.input_port = static_cast<std::uint16_t>(host_input_port_->value());
        host_cfg.clients = static_cast<std::uint8_t>(host_clients_->value());
        host_cfg.session_timeout_seconds = static_cast<std::uint16_t>(session_timeout_seconds());
        host_cfg.player_reconnect_timeout_seconds =
            static_cast<std::uint16_t>(player_reconnect_timeout_seconds());
        host_cfg.allow_new_users =
            settings_allow_new_users_ != nullptr && settings_allow_new_users_->isChecked();
        host_cfg.host_role = host_role_is_viewer(host_role_)
            ? archstreamer::ParticipantRole::Viewer
            : archstreamer::ParticipantRole::Player;
        host_cfg.session_mode = selected_mode(host_mode_);
        host_cfg.gpu.encode_gpu = selected_encode_gpu_id();
        host_cfg.gpu.separate_render_gpu =
            settings_separate_render_gpu_ != nullptr &&
            settings_separate_render_gpu_->isChecked();
        host_cfg.gpu.render_gpu = selected_render_gpu_id();
        const auto renderer = selected_graphics_api_id();
        if (renderer == QLatin1String("opengl")) {
            host_cfg.gpu.graphics_api = archstreamer::GraphicsApiPreference::OpenGL;
        } else if (renderer == QLatin1String("vulkan")) {
            host_cfg.gpu.graphics_api = archstreamer::GraphicsApiPreference::Vulkan;
        } else {
            host_cfg.gpu.graphics_api = archstreamer::GraphicsApiPreference::Auto;
        }
        host_cfg.emulator.resolution.switch_scale = selected_switch_resolution_scale();
        host_cfg.emulator.resolution.retroarch_scale = selected_retroarch_resolution_scale();
        host_cfg.owner_gui_pid = static_cast<int>(QCoreApplication::applicationPid());
        host_cfg.verbose = current_log_level() == GuiLogLevel::Verbose;
        host_cfg.media.video.enabled = host_video_->isChecked();
        host_cfg.media.video.port = static_cast<std::uint16_t>(host_video_port_->value());
        host_cfg.media.video.resolution = selected_host_capture_resolution().toStdString();
        host_cfg.media.audio.enabled = host_audio_->isChecked();
        host_cfg.media.audio.port = static_cast<std::uint16_t>(host_audio_port_->value());
        host_cfg.media.host_local_watch =
            host_local_media_ != nullptr && host_local_media_->isChecked();
        if (bridge_index >= 0) {
            host_cfg.pads.bridge_controller_index = static_cast<std::size_t>(bridge_index);
        }
        if (host_game_picker_->hasSelection()) {
            host_cfg.game.selector = *host_game_picker_->selectedGameId();
            persisted_host_game_id_ = QString::fromStdString(*host_cfg.game.selector);
        }
        persist_settings_if_idle();

        for (const auto& arg : archstreamer::host_app_config_to_argv(host_cfg)) {
            args << QString::fromStdString(arg);
        }
    }
    if (host_audio_->isChecked()) {
        append_log(
            host_log_,
            QString("Audio streaming enabled on base UDP port %1 (captures default output monitor).")
                .arg(host_audio_port_->value()));
    }
    args << host_debug_args_;

    append_log(
        host_log_,
        "Persistent lobby: sessions can start/stop without shutting down the host. "
        "Press Stop Host only when you want host_runner to exit.");

    client_port_->setValue(host_control_port_->value());
    client_input_port_->setValue(host_input_port_->value());
    client_mode_->setCurrentIndex(host_mode_->currentIndex());

    QString program;
    QStringList launch_args = args;
    if (running_inside_flatpak()) {
        const auto native = resolve_native_host_runner(native_host_runner_override());
        if (native.isEmpty()) {
            host_status_->setText("Host failed to start");
            append_log(
                host_log_,
                "Flatpak Host needs a native host_runner. Set Paths → Native host_runner "
                "or ARCHSTREAMER_HOST_RUNNER to a host OS build (gamescope/uinput).",
                GuiLogLevel::Quiet);
            return;
        }
        program = QStringLiteral("flatpak-spawn");
        launch_args.prepend(native);
        launch_args.prepend(QStringLiteral("--host"));
        append_log(
            host_log_,
            QString("Flatpak: spawning native host via flatpak-spawn --host %1").arg(native));
    } else {
        program = host_runner_program();
    }
    host_status_->setText("Host starting");
    host_log_->appendPlainText("Starting " + program + " " + launch_args.join(' '));
    const auto host_file_log =
        log_root_path() / ("host_" + std::to_string(host_control_port_->value()) + ".log");
    append_log(
        host_log_,
        QString("Host file log: %1")
            .arg(QString::fromStdString(host_file_log.string())));
    start_host_file_log_tail(host_file_log);
    if (bridge_index >= 0) {
        append_log(
            host_log_,
            QString("Host Player as P1; launching when requirements are met (mode=%1).")
                .arg(mode_name(selected_mode(host_mode_))));
    } else {
        append_log(
            host_log_,
            QString("Host Viewer: waiting up to %1s for remote players (mode=%2, max clients=%3).")
                .arg(session_timeout_seconds())
                .arg(mode_name(selected_mode(host_mode_)))
                .arg(host_clients_->value()));
        append_log(
            host_log_,
            QString("Disconnected players may rejoin for up to %1s.")
                .arg(player_reconnect_timeout_seconds()));
    }
    host_process_->start(program, launch_args);
    if (!host_process_->waitForStarted(3000)) {
        stop_host_file_log_tail();
        host_status_->setText("Host failed to start");
        host_log_->appendPlainText("Failed to start host_runner: " + host_process_->errorString());
        return;
    }
    host_status_->setText(QString("Host running on port %1").arg(host_control_port_->value()));
    if (host_advertise_ != nullptr && host_advertise_->isChecked()) {
        sync_host_advertise(true);
    }
    // Give host_runner time to bring up capture/fanout before opening the local receiver.
    if (host_local_media_ != nullptr && host_local_media_->isChecked()) {
        QTimer::singleShot(2500, this, [this] {
            sync_host_local_media();
        });
    }
}

void MainWindow::request_host_exit() {
    if (adopted_host_runner_pid_ > 0) {
        request_host_runner_stop(adopted_host_runner_pid_);
    } else {
        host_process_->terminate();
    }
}

/**
 * Ask the host to stop and return at once. It closes its games and copies their
 * saves before it exits, so killing it early loses progress, and blocking here
 * would freeze the window. finish_host_stop() runs once it is gone.
 */
void MainWindow::stop_host() {
    stop_host_local_media();
    sync_host_advertise(false);
    if (!host_running()) {
        stop_host_file_log_tail();
        return;
    }
    start_host_after_stop_ = false;
    if (host_stopping()) {
        host_status_->setText("Host stopping");
        append_log(host_log_, "Host is still closing games and saving.");
        return;
    }
    host_status_->setText("Host stopping");
    append_log(host_log_, "Stopping host. Games close and save first, which can take several seconds.");
    request_host_exit();
    if (host_stop_timer_ == nullptr) {
        host_stop_timer_ = new QTimer(this);
        connect(host_stop_timer_, &QTimer::timeout, this, [this] { poll_host_stop(); });
    }
    host_stop_deadline_.setRemainingTime(HostStopGrace);
    host_stop_timer_->start(100);
}

void MainWindow::poll_host_stop() {
    // Our own child reports through QProcess::finished instead.
    if (adopted_host_runner_pid_ > 0 && !host_runner_alive(adopted_host_runner_pid_)) {
        finish_host_stop();
        return;
    }
    if (!host_stop_deadline_.hasExpired()) {
        return;
    }
    host_stop_deadline_ = QDeadlineTimer(QDeadlineTimer::Forever);
    append_log(host_log_, "Host did not stop in time; killing it.", GuiLogLevel::Quiet);
    if (adopted_host_runner_pid_ > 0) {
        kill_host_runner(adopted_host_runner_pid_);
    } else {
        host_process_->kill();
    }
}

void MainWindow::finish_host_stop() {
    if (!host_stopping()) {
        return;
    }
    host_stop_timer_->stop();
    adopted_host_runner_pid_ = 0;
    host_status_->setText("Host stopped");
    append_log(host_log_, "Host stopped.");
    if (std::exchange(start_host_after_stop_, false)) {
        QTimer::singleShot(0, this, [this] { start_host(); });
    }
}

/** Closing the window must not cut saves short, but must not wait for them either. */
void MainWindow::release_host_on_close() {
    stop_host_local_media();
    sync_host_advertise(false);
    if (!host_running()) {
        return;
    }
    request_host_exit();
    if (adopted_host_runner_pid_ > 0) {
        return;
    }
    host_process_->disconnect(this);
#if defined(Q_OS_WIN)
    if (!host_process_->waitForFinished(400)) {
        host_process_->kill();
        host_process_->waitForFinished(400);
    }
#else
    // Leaked on purpose: ~QProcess kills a child that is still running. The host
    // finishes saving on its own and exits.
    host_process_->setParent(nullptr);
    host_process_ = nullptr;
#endif
}

void MainWindow::stop_host_local_media() {
    if (host_local_media_poll_timer_ != nullptr) {
        host_local_media_poll_timer_->stop();
    }
    if (host_local_video_controller_) {
        // Surface only — never touch GStreamer on the GUI/X11 thread.
        host_local_video_controller_->endSession();
    }
    if (host_local_receiver_) {
        // Disconnect (gst-launch / appsink drain) off the GUI thread so Ctrl+C and
        // "Watch stream locally" close do not freeze the desktop.
        auto doomed = std::move(host_local_receiver_);
        std::thread([pipeline = std::move(doomed)]() mutable {
            try {
                if (pipeline) {
                    pipeline->disconnect();
                }
            } catch (...) {
            }
            pipeline.reset();
        }).detach();
    }
    if (host_local_video_controller_) {
        host_local_video_controller_.reset();
    }
}

void MainWindow::start_local_video_watch(const std::string& video_uri) {
    if (video_uri.empty()) {
        append_log(host_log_, "Local session view has no video address.", GuiLogLevel::Quiet);
        return;
    }
    if (host_local_media_ != nullptr && host_local_media_->isChecked()) {
        const QSignalBlocker block(host_local_media_);
        host_local_media_->setChecked(false);
    }

    archstreamer::MediaEndpoint endpoint;
    endpoint.video_uri = video_uri;

    try {
        stop_host_local_media();
        std::uint64_t embed_xid = 0;
        std::shared_ptr<archstreamer::VideoEmbedBridge> video_embed;
#ifndef _WIN32
        video_embed = std::make_shared<archstreamer::VideoEmbedBridge>();
        host_local_video_controller_ = std::make_unique<ClientVideoController>(this);
        host_local_video_controller_->setVideoEmbedBridge(video_embed);
        host_local_video_controller_->setTitleFromGame(
            QStringLiteral("Host"),
            QStringLiteral("Session view"));
        host_local_video_controller_->setMode(ClientVideoMode::TopLevel);
        host_local_video_controller_->prepareForSession();
        host_local_video_controller_->showForMedia();
        embed_xid = host_local_video_controller_->embedXid();
        QObject::connect(
            host_local_video_controller_.get(),
            &ClientVideoController::userClosed,
            this,
            [this] {
                QTimer::singleShot(0, this, [this] { stop_host_local_media(); });
            });
#endif
        auto playback = std::make_unique<archstreamer::ClientMediaPlayback>();
        playback->connect(
            endpoint,
            archstreamer::ClientMediaPlayback::Strategy::Legacy,
            embed_xid,
            video_embed);
        if (video_embed) {
            int w = 0;
            int h = 0;
            std::uint64_t serial = 0;
            if (video_embed->take_size(w, h, serial)) {
                playback->apply_video_overlay_geometry(w, h);
            }
        }
        host_local_receiver_ = std::move(playback);
        if (host_local_media_poll_timer_ == nullptr) {
            host_local_media_poll_timer_ = new QTimer(this);
            host_local_media_poll_timer_->setInterval(500);
            connect(host_local_media_poll_timer_, &QTimer::timeout, this, [this] {
                if (!host_local_receiver_) {
                    return;
                }
                try {
                    if (host_local_video_controller_ && host_local_receiver_) {
                        if (auto* surface = host_local_video_controller_->surface()) {
                            host_local_receiver_->apply_video_overlay_geometry(
                                surface->width(),
                                surface->height());
                        }
                    }
                    if (host_local_receiver_->poll()) {
                        append_log(host_log_, "Local watch: audio output device changed; playback rebound.");
                    }
                } catch (const std::exception& error) {
                    append_log(
                        host_log_,
                        QString("Local watch audio rebind failed: %1").arg(error.what()),
                        GuiLogLevel::Quiet);
                }
            });
        }
        host_local_media_poll_timer_->start();
#ifndef _WIN32
        if (host_local_video_controller_ && host_local_receiver_) {
            if (auto* surface = host_local_video_controller_->surface()) {
                QObject::connect(
                    surface,
                    &ArchStreamerVideoSurface::geometryChanged,
                    this,
                    [this](int w, int h) {
                        if (host_local_receiver_) {
                            host_local_receiver_->apply_video_overlay_geometry(w, h);
                        }
                    });
            }
        }
#endif
        append_log(
            host_log_,
            QStringLiteral("Watching session video at %1.")
                .arg(QString::fromStdString(video_uri)));
    } catch (const std::exception& error) {
        stop_host_local_media();
        append_log(
            host_log_,
            QString("Local session view failed: %1").arg(error.what()),
            GuiLogLevel::Quiet);
    }
}

void MainWindow::sync_host_local_media() {
    if (host_local_media_ == nullptr) {
        return;
    }
    const bool want = host_local_media_->isChecked();
    const bool host_up =
        host_running();
    const bool streaming = host_video_->isChecked() || host_audio_->isChecked();

    if (!want || !host_up || !streaming) {
        if (host_local_receiver_) {
            append_log(host_log_, "Local stream watch stopped.");
        }
        stop_host_local_media();
        return;
    }

    archstreamer::MediaEndpoint endpoint;
    if (host_video_->isChecked()) {
        endpoint.video_uri = archstreamer::rtp_h264_uri(
            "127.0.0.1",
            static_cast<std::uint16_t>(host_video_port_->value()));
    }
    if (host_audio_->isChecked()) {
        endpoint.audio_uri = archstreamer::rtp_opus_uri(
            "127.0.0.1",
            static_cast<std::uint16_t>(host_audio_port_->value()));
    }

    try {
        stop_host_local_media();
        const bool use_synced =
            client_synced_av_ != nullptr && client_synced_av_->isChecked();
        std::uint64_t embed_xid = 0;
        std::shared_ptr<archstreamer::VideoEmbedBridge> video_embed;
#ifndef _WIN32
        if (host_video_->isChecked() && !use_synced) {
            video_embed = std::make_shared<archstreamer::VideoEmbedBridge>();
            host_local_video_controller_ = std::make_unique<ClientVideoController>(this);
            host_local_video_controller_->setVideoEmbedBridge(video_embed);
            host_local_video_controller_->setTitleFromGame(
                QStringLiteral("Host"),
                QStringLiteral("Watch locally"));
            host_local_video_controller_->setMode(ClientVideoMode::TopLevel);
            host_local_video_controller_->prepareForSession();
            host_local_video_controller_->showForMedia();
            embed_xid = host_local_video_controller_->embedXid();
            QObject::connect(
                host_local_video_controller_.get(),
                &ClientVideoController::userClosed,
                this,
                [this] {
                    if (host_local_media_ != nullptr) {
                        host_local_media_->setChecked(false);
                    }
                    // Defer so we are not inside closeEvent; disconnect still runs on
                    // the GUI thread but after request_stop so the wait is brief.
                    QTimer::singleShot(0, this, [this] { stop_host_local_media(); });
                });
        }
#endif
        auto playback = std::make_unique<archstreamer::ClientMediaPlayback>();
        playback->connect(
            endpoint,
            use_synced
                ? archstreamer::ClientMediaPlayback::Strategy::Synced
                : archstreamer::ClientMediaPlayback::Strategy::Legacy,
            embed_xid,
            video_embed);
        if (video_embed) {
            int w = 0;
            int h = 0;
            std::uint64_t serial = 0;
            if (video_embed->take_size(w, h, serial)) {
                playback->apply_video_overlay_geometry(w, h);
            }
        }
        host_local_receiver_ = std::move(playback);
        if (host_local_media_poll_timer_ == nullptr) {
            host_local_media_poll_timer_ = new QTimer(this);
            host_local_media_poll_timer_->setInterval(500);
            connect(host_local_media_poll_timer_, &QTimer::timeout, this, [this] {
                if (!host_local_receiver_) {
                    return;
                }
                try {
                    if (host_local_video_controller_ && host_local_receiver_) {
                        if (auto* surface = host_local_video_controller_->surface()) {
                            host_local_receiver_->apply_video_overlay_geometry(
                                surface->width(),
                                surface->height());
                        }
                    }
                    if (host_local_receiver_->poll()) {
                        append_log(host_log_, "Local watch: audio output device changed; playback rebound.");
                    }
                } catch (const std::exception& error) {
                    append_log(
                        host_log_,
                        QString("Local watch audio rebind failed: %1").arg(error.what()),
                        GuiLogLevel::Quiet);
                }
            });
        }
        host_local_media_poll_timer_->start();
        // Keep a live geometry path: surface resize → apply immediately.
#ifndef _WIN32
        if (host_local_video_controller_ && host_local_receiver_) {
            if (auto* surface = host_local_video_controller_->surface()) {
                QObject::connect(
                    surface,
                    &ArchStreamerVideoSurface::geometryChanged,
                    this,
                    [this](int w, int h) {
                        if (host_local_receiver_) {
                            host_local_receiver_->apply_video_overlay_geometry(w, h);
                        }
                    });
            }
        }
#endif
        append_log(
            host_log_,
            QString("Watching local stream (video port %1, audio port %2, %3).")
                .arg(host_video_port_->value())
                .arg(host_audio_port_->value())
                .arg(use_synced ? "synced A/V" : "legacy dual pipeline"));
    } catch (const std::exception& error) {
        stop_host_local_media();
        append_log(host_log_, QString("Local stream watch failed: %1").arg(error.what()), GuiLogLevel::Quiet);
    }
}

#endif // ARCHSTREAMER_HAS_HOST

} // namespace archstreamer::gui
