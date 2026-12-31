// The Client tab's connection type: its fields, and changing it during a game.
#include "main_window.hpp"

#include "game_picker_widget.hpp"
#include "gui_logging.hpp"
#include "wireguard_tunnels.hpp"

#include "client/host_connection.hpp"

#include <QComboBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMetaObject>
#include <QPushButton>
#include <QSettings>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QVBoxLayout>

#include <algorithm>
#include <chrono>
#include <exception>
#include <thread>
#include <utility>

namespace archstreamer::gui {
namespace {

const QString RaisedTunnelKey = QStringLiteral("connection/raisedTunnel");

QString type_hint(ConnectionType type) {
    switch (type) {
    case ConnectionType::Vpn: return QStringLiteral("For playing away from home.");
    case ConnectionType::Vpn443: return QStringLiteral("For Wi-Fi that connects but breaks up the video.");
    case ConnectionType::VpnTcp:
        return QStringLiteral("For Wi-Fi where port 443 still breaks up. Adds a little delay.");
    case ConnectionType::Direct: break;
    }
    return {};
}

void show_row(QFormLayout* form, QWidget* field, bool visible) {
    field->setVisible(visible);
    if (auto* label = form->labelForField(field); label != nullptr) {
        label->setVisible(visible);
    }
}

/** A form without margins, to show and hide as a whole. */
QFormLayout* add_fields(QVBoxLayout* box, QWidget*& fields) {
    fields = new QWidget();
    auto* form = new QFormLayout(fields);
    form->setContentsMargins(0, 0, 0, 0);
    box->addWidget(fields);
    return form;
}

} // namespace

QWidget* MainWindow::build_connection_box(QWidget* page) {
    // Not rows of the session form: QFormLayout collapses rows next to a wrapped, changing text.
    auto* parent = new QGroupBox("Connection", page);
    auto* box = new QVBoxLayout(parent);
    client_connection_type_ = new QComboBox(parent);
    for (const auto type : ConnectionTypes) {
        client_connection_type_->addItem(QString::fromUtf8(connection_type_label(type)));
    }
    client_vpn_host_ = new QLineEdit(parent);
    client_vpn_host_->setPlaceholderText("10.x.x.x");
    client_vpn_host_->setToolTip(
        "The host's address on the VPN. Not its home address: the video would not arrive.");
    client_vpn_tunnel_ = new QLineEdit(parent);
    client_vpn_tunnel_->setToolTip("Exactly as WireGuard shows it. Each connection type has its own.");
    client_wstunnel_url_ = new QLineEdit(parent);
    client_wstunnel_url_->setPlaceholderText("wss://example.com:443");
    client_wstunnel_secret_ = new QLineEdit(parent);
    client_wstunnel_secret_->setEchoMode(QLineEdit::Password);
    client_connection_link_ = new QPushButton("Paste connection link…", parent);
    client_switch_connection_ = new QPushButton("Switch connection", parent);
    client_switch_connection_->setToolTip(
        "Move the running game to the connection chosen here. The host keeps your seat for about a minute.");
    client_connection_status_ = new QLabel(parent);
    client_connection_status_->setWordWrap(true);

    box->addWidget(client_connection_type_);
    box->addWidget(client_connection_status_);
    box->addWidget(client_switch_connection_);
    auto* vpn = add_fields(box, client_vpn_fields_);
    vpn->addRow("Host VPN address", client_vpn_host_);
    vpn->addRow("WireGuard tunnel", client_vpn_tunnel_);
    auto* tcp = add_fields(box, client_tcp_fields_);
    tcp->addRow("wstunnel address", client_wstunnel_url_);
    tcp->addRow("wstunnel secret", client_wstunnel_secret_);
    box->addWidget(client_connection_link_);

    connect(client_connection_type_, &QComboBox::currentIndexChanged, this, [this](int index) {
        client_connection_.type = ConnectionTypes[static_cast<std::size_t>(std::max(index, 0))];
        connection_changed();
        refresh_connection_rows();
    });
    const auto edits = [this](QLineEdit* field, auto store) {
        connect(field, &QLineEdit::textEdited, this, [this, store](const QString& text) {
            store(text.trimmed().toStdString());
            connection_changed();
        });
    };
    edits(client_vpn_host_, [this](std::string text) { client_connection_.host_address = std::move(text); });
    edits(client_vpn_tunnel_, [this](std::string text) {
        switch (client_connection_.type) {
        case ConnectionType::Vpn: client_connection_.vpn_tunnel = std::move(text); break;
        case ConnectionType::Vpn443: client_connection_.vpn443_tunnel = std::move(text); break;
        case ConnectionType::VpnTcp: client_connection_.tcp_tunnel = std::move(text); break;
        case ConnectionType::Direct: break;
        }
    });
    edits(client_wstunnel_url_, [this](std::string text) { client_connection_.wstunnel_url = std::move(text); });
    edits(client_wstunnel_secret_, [this](std::string text) {
        client_connection_.wstunnel_secret = std::move(text);
    });
    connect(client_wstunnel_secret_, &QLineEdit::editingFinished, this, [this] { store_wstunnel_secret(); });
    connect(client_connection_link_, &QPushButton::clicked, this, [this] { paste_connection_link(); });
    connect(client_switch_connection_, &QPushButton::clicked, this, [this] { switch_client_connection(); });

    host_connection_ = std::make_unique<HostConnection>(
        make_wireguard_tunnels(),
        make_wstunnel_carrier(),
        HostConnection::Hooks{
            host_answers,
            [] {
                return QSettings("ArchStreamer", "ArchStreamer").value(RaisedTunnelKey).toString().toStdString();
            },
            [](const std::string& tunnel) {
                QSettings settings("ArchStreamer", "ArchStreamer");
                if (tunnel.empty()) {
                    settings.remove(RaisedTunnelKey);
                } else {
                    settings.setValue(RaisedTunnelKey, QString::fromStdString(tunnel));
                }
            },
            [this](const std::string& line) {
                QMetaObject::invokeMethod(this, [this, line] {
                    append_log(client_log_, QString::fromStdString(line), GuiLogLevel::Quiet);
                }, Qt::QueuedConnection);
            },
        });
    return parent;
}

HostRoute MainWindow::client_route() const {
    return {
        client_host_ != nullptr ? client_host_->text().trimmed().toStdString() : std::string{},
        client_alt_host_ != nullptr ? client_alt_host_->text().trimmed().toStdString() : std::string{},
        client_connection_,
    };
}

void MainWindow::connection_changed() {
    // The next join has to find the host again.
    if (!client_session_live_.load() && !client_switching_) {
        client_session_host_.clear();
    }
    show_connection_status({});
    persist_settings_if_idle();
}

void MainWindow::show_connection_status(const QString& problem) {
    if (client_connection_status_ == nullptr) {
        return;
    }
    const bool playing = client_session_live_.load() && client_active_route_.has_value();
    const bool changed = playing && client_route() != *client_active_route_;
    client_switch_connection_->setEnabled(changed && !client_switching_);
    client_switch_connection_->setText(client_switching_ ? "Switching…" : "Switch connection");
    auto text = problem;
    if (text.isEmpty() && changed && !client_switching_) {
        text = QStringLiteral("Still on %1. Press Switch connection to change.")
                   .arg(QString::fromUtf8(connection_type_label(client_active_route_->settings.type)));
    }
    if (text.isEmpty()) {
        text = type_hint(client_connection_.type);
    }
    client_connection_status_->setText(text);
    client_connection_status_->setVisible(!text.isEmpty());
    client_switch_connection_->setVisible(playing || client_switching_);
}

void MainWindow::refresh_connection_rows() {
    const auto& now = client_connection_;
    const bool vpn = now.type != ConnectionType::Direct;
    const bool tcp = now.type == ConnectionType::VpnTcp;
    const QSignalBlocker blocker(client_connection_type_);
    client_connection_type_->setCurrentIndex(static_cast<int>(now.type));
    client_vpn_host_->setText(QString::fromStdString(now.host_address));
    client_vpn_tunnel_->setText(QString::fromStdString(now.tunnel()));
    client_wstunnel_url_->setText(QString::fromStdString(now.wstunnel_url));
    client_wstunnel_secret_->setText(QString::fromStdString(now.wstunnel_secret));
    client_vpn_fields_->setVisible(vpn);
    client_tcp_fields_->setVisible(tcp);
    client_connection_link_->setVisible(vpn);
    if (client_host_row_ != nullptr) {
        show_row(client_form_, client_host_row_, !vpn);
    }
    if (client_alt_host_ != nullptr) {
        show_row(client_form_, client_alt_host_, !vpn);
    }
    show_connection_status({});
}

void MainWindow::store_wstunnel_secret() {
    try {
        save_wstunnel_secret(client_connection_.wstunnel_secret);
    } catch (const std::exception& error) {
        append_log(client_log_, QString::fromUtf8(error.what()), GuiLogLevel::Quiet);
    }
}

void MainWindow::paste_connection_link() {
    bool ok = false;
    const auto link = QInputDialog::getText(
        this,
        QStringLiteral("Connection link"),
        QStringLiteral("Paste the text of the connection QR (archstreamer://connection?…):"),
        QLineEdit::Password,
        {},
        &ok).trimmed();
    if (!ok || link.isEmpty()) {
        return;
    }
    const auto next = apply_connection_link(client_connection_, link.toStdString());
    if (!next.has_value()) {
        QMessageBox::warning(this, QStringLiteral("Connection link"), QStringLiteral("That is not a connection link."));
        return;
    }
    client_connection_ = *next;
    store_wstunnel_secret();
    connection_changed();
    refresh_connection_rows();
}

void MainWindow::load_connection_settings(QSettings& settings) {
    auto& now = client_connection_;
    const auto read = [&](const char* key, std::string& field) {
        field = settings.value(key, QString::fromStdString(field)).toString().toStdString();
    };
    now.type = connection_type_from_id(settings.value("connection/type").toString().toStdString());
    read("connection/hostAddress", now.host_address);
    read("connection/vpnTunnel", now.vpn_tunnel);
    read("connection/vpn443Tunnel", now.vpn443_tunnel);
    read("connection/tcpTunnel", now.tcp_tunnel);
    read("connection/wstunnelUrl", now.wstunnel_url);
    now.wstunnel_secret = load_wstunnel_secret();
    refresh_connection_rows();
}

void MainWindow::save_connection_settings(QSettings& settings) const {
    const auto& now = client_connection_;
    settings.setValue("connection/type", QString::fromUtf8(connection_type_id(now.type)));
    settings.setValue("connection/hostAddress", QString::fromStdString(now.host_address));
    settings.setValue("connection/vpnTunnel", QString::fromStdString(now.vpn_tunnel));
    settings.setValue("connection/vpn443Tunnel", QString::fromStdString(now.vpn443_tunnel));
    settings.setValue("connection/tcpTunnel", QString::fromStdString(now.tcp_tunnel));
    settings.setValue("connection/wstunnelUrl", QString::fromStdString(now.wstunnel_url));
}

HostConnection::Status MainWindow::connection_status_callback() {
    return [this](const std::string& text) {
        QMetaObject::invokeMethod(this, [this, text = QString::fromStdString(text)] {
            append_log(client_log_, text);
            client_catalog_status_->setText(text);
            show_connection_status(text);
        }, Qt::QueuedConnection);
    };
}

void MainWindow::switch_client_connection() {
    if (client_switching_ || !client_session_live_.load() || !client_active_route_.has_value()) {
        return;
    }
    const auto from = *client_active_route_;
    const auto to = client_route();
    if (const auto problem = host_connection_->switch_problem(from, to); !problem.empty()) {
        show_connection_status(QString::fromStdString(problem));
        return;
    }
    client_switching_ = true;
    show_connection_status(QStringLiteral("Switching…"));
    // Without a goodbye, the host keeps the seat.
    client_keep_seat_->store(true);
    stop_client();

    if (client_switch_thread_.joinable()) {
        client_switch_thread_.join();
    }
    const auto port = static_cast<std::uint16_t>(client_port_->value());
    client_switch_thread_ = std::thread([this, from, to, port, status = connection_status_callback()] {
        try {
            // Lets the host see the old connection close before its tunnel goes.
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            const auto switched = host_connection_->switch_over(from, to, port, status);
            const auto addresses = switched.route.candidates();
            auto address = addresses.front();
            for (const auto& candidate : addresses) {
                if (host_answers(candidate, port)) {
                    address = candidate;
                    break;
                }
            }
            QMetaObject::invokeMethod(this, [this, switched, address] {
                client_switching_ = false;
                client_connection_.type = switched.route.settings.type;
                client_session_host_ = QString::fromStdString(address);
                refresh_connection_rows();
                client_game_picker_->setSelectedGameId(client_session_game_);
                start_client(true);
                if (!switched.problem.empty()) {
                    const auto text = QStringLiteral("Stayed on %1. %2")
                        .arg(QString::fromUtf8(connection_type_label(switched.route.settings.type)),
                             QString::fromStdString(switched.problem));
                    append_log(client_log_, text);
                    show_connection_status(text);
                }
            }, Qt::QueuedConnection);
        } catch (const std::exception& error) {
            QMetaObject::invokeMethod(this, [this, text = QString::fromUtf8(error.what())] {
                client_switching_ = false;
                client_session_host_.clear();
                append_log(client_log_, QStringLiteral("Switch failed: %1").arg(text), GuiLogLevel::Quiet);
                show_connection_status(
                    text + QStringLiteral(" The host keeps your seat for about a minute: Connect and Join the same game."));
            }, Qt::QueuedConnection);
        }
    });
}

void MainWindow::stop_client_switch() {
    if (host_connection_) {
        host_connection_->cancel();
    }
    if (client_switch_thread_.joinable()) {
        client_switch_thread_.join();
    }
}

} // namespace archstreamer::gui
