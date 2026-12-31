#include "wireguard_tunnels.hpp"

#ifdef _WIN32
// winsock2.h must come before windows.h.
#include "common/platform/default_platform.hpp"

#include <objbase.h>
#include <shellapi.h>
#include <wincrypt.h>
#endif

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QNetworkProxy>
#include <QProcess>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <QTcpSocket>
#include <QUdpSocket>

#include "client/connection_settings.hpp"
#include "common/platform/default_platform.hpp"
#include "common/platform/paths.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>

namespace archstreamer::gui {
namespace {

constexpr std::uint16_t WireGuardPort = 51820;

#ifdef _WIN32

QString wireguard_exe() {
    const auto root = qEnvironmentVariable("ProgramFiles", QStringLiteral("C:\\Program Files"));
    return QDir::toNativeSeparators(root + QStringLiteral("/WireGuard/wireguard.exe"));
}

class WindowsTunnels : public TunnelControl {
public:
    std::string unavailable() override {
        return QFileInfo::exists(wireguard_exe()) ? std::string{} : "WireGuard is not installed.";
    }

    bool is_on(const std::string& tunnel) override {
        const auto manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
        if (manager == nullptr) {
            return false;
        }
        const auto name = QStringLiteral("WireGuardTunnel$%1").arg(QString::fromStdString(tunnel)).toStdWString();
        bool running = false;
        if (const auto service = OpenServiceW(manager, name.c_str(), SERVICE_QUERY_STATUS); service != nullptr) {
            SERVICE_STATUS status{};
            running = QueryServiceStatus(service, &status) != 0 && status.dwCurrentState == SERVICE_RUNNING;
            CloseServiceHandle(service);
        }
        CloseServiceHandle(manager);
        return running;
    }

    std::vector<std::string> in_the_way(const std::string& tunnel) override {
        // Like the WireGuard app: one at a time, unless its administrator setting allows more.
        // Tunnels to one server share an address, and Windows gives it to one adapter only.
        DWORD several = 0;
        DWORD size = sizeof(several);
        if (RegGetValueW(
                HKEY_LOCAL_MACHINE, L"Software\\WireGuard", L"MultipleSimultaneousTunnels",
                RRF_RT_REG_DWORD, nullptr, &several, &size) == ERROR_SUCCESS && several != 0) {
            return {};
        }
        const auto manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_ENUMERATE_SERVICE);
        if (manager == nullptr) {
            return {};
        }
        const auto prefix = QStringLiteral("WireGuardTunnel$");
        std::vector<std::string> names;
        std::vector<ENUM_SERVICE_STATUS_PROCESSW> found(1024);
        DWORD resume = 0;
        bool more = true;
        while (more) {
            DWORD needed = 0;
            DWORD count = 0;
            const auto bytes = static_cast<DWORD>(found.size() * sizeof(found.front()));
            const bool done = EnumServicesStatusExW(
                manager, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_ACTIVE,
                reinterpret_cast<BYTE*>(found.data()), bytes, &needed, &count, &resume, nullptr) != 0;
            more = !done && GetLastError() == ERROR_MORE_DATA && count > 0;
            for (DWORD i = 0; i < count; ++i) {
                const auto service = QString::fromWCharArray(found[i].lpServiceName);
                if (!service.startsWith(prefix, Qt::CaseInsensitive)) {
                    continue;
                }
                // change() puts the name in a command line.
                if (const auto name = service.mid(prefix.size()).toStdString();
                    name != tunnel && is_tunnel_name(name)) {
                    names.push_back(name);
                }
            }
        }
        CloseServiceHandle(manager);
        return names;
    }

    std::string change(const std::string& on, const std::vector<std::string>& off) override {
        // One elevated cmd for all of it, so Windows asks once. The names were checked by
        // is_tunnel_name, so none of them can end a quote or start another command.
        const auto exe = wireguard_exe();
        QStringList steps;
        for (const auto& name : off) {
            steps << QStringLiteral("start \"\" /wait \"%1\" /uninstalltunnelservice %2")
                         .arg(exe, QString::fromStdString(name));
        }
        if (!on.empty()) {
            const auto config = QFileInfo(exe).absolutePath() +
                QStringLiteral("/Data/Configurations/%1.conf.dpapi").arg(QString::fromStdString(on));
            steps << QStringLiteral("start \"\" /wait \"%1\" /installtunnelservice \"%2\"")
                         .arg(exe, QDir::toNativeSeparators(config));
        }
        const auto arguments = QStringLiteral("/d /s /c \"%1\"").arg(steps.join(QStringLiteral(" & "))).toStdWString();
        const auto shell = QDir::toNativeSeparators(
            qEnvironmentVariable("SystemRoot", QStringLiteral("C:\\Windows")) +
            QStringLiteral("/System32/cmd.exe")).toStdWString();

        const auto com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        SHELLEXECUTEINFOW run{};
        run.cbSize = sizeof(run);
        run.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
        run.lpVerb = L"runas";
        run.lpFile = shell.c_str();
        run.lpParameters = arguments.c_str();
        run.nShow = SW_HIDE;
        std::string failed;
        if (ShellExecuteExW(&run) == 0) {
            const auto error = GetLastError();
            failed = error == ERROR_CANCELLED
                ? "Windows needs your permission to switch tunnels."
                : "Windows could not start it (error " + std::to_string(error) + ").";
        } else if (run.hProcess != nullptr) {
            // WireGuard shows its own message box for an unknown name, which waits for the user.
            WaitForSingleObject(run.hProcess, 30'000);
            CloseHandle(run.hProcess);
        }
        if (SUCCEEDED(com)) {
            CoUninitialize();
        }
        return failed;
    }
};

#else

struct CommandResult {
    int code = -1;
    QString output;
    QString error;
};

CommandResult run_command(const QString& program, const QStringList& arguments, int timeout_ms = 5'000) {
    QProcess process;
    process.start(program, arguments);
    if (!process.waitForFinished(timeout_ms) || process.exitStatus() != QProcess::NormalExit) {
        process.kill();
        process.waitForFinished(1'000);
        return {};
    }
    return {
        process.exitCode(),
        QString::fromUtf8(process.readAllStandardOutput()),
        QString::fromUtf8(process.readAllStandardError()).trimmed()};
}

class LinuxTunnels : public TunnelControl {
public:
    std::string unavailable() override {
        if (QFileInfo::exists(QStringLiteral("/.flatpak-info"))) {
            return "The Flatpak version cannot switch tunnels.";
        }
        if (QStandardPaths::findExecutable(QStringLiteral("nmcli")).isEmpty() &&
            (QStandardPaths::findExecutable(QStringLiteral("wg-quick")).isEmpty() ||
             QStandardPaths::findExecutable(QStringLiteral("pkexec")).isEmpty())) {
            return "Switching tunnels needs NetworkManager, or wg-quick and pkexec.";
        }
        return {};
    }

    bool is_on(const std::string& tunnel) override {
        // wg-quick names the network interface after the tunnel.
        const auto name = QString::fromStdString(tunnel);
        if (QFileInfo::exists(QStringLiteral("/sys/class/net/%1").arg(name))) {
            return true;
        }
        const auto active = run_command(
            QStringLiteral("nmcli"),
            {QStringLiteral("-t"), QStringLiteral("-f"), QStringLiteral("NAME,TYPE"),
             QStringLiteral("connection"), QStringLiteral("show"), QStringLiteral("--active")});
        return active.output.split(QLatin1Char('\n')).contains(name + QStringLiteral(":wireguard"));
    }

    std::vector<std::string> in_the_way(const std::string& tunnel) override {
        // NetworkManager runs any number at once, so only one with the same address matters.
        // A wg-quick tunnel's address is in a file that only root can read.
        const auto name = QString::fromStdString(tunnel);
        const auto wanted = managed(name) ? addresses(name) : QStringList{};
        if (wanted.isEmpty()) {
            return {};
        }
        const auto active = run_command(
            QStringLiteral("nmcli"),
            {QStringLiteral("-t"), QStringLiteral("-e"), QStringLiteral("no"), QStringLiteral("-f"),
             QStringLiteral("TYPE,FILENAME,NAME"), QStringLiteral("connection"), QStringLiteral("show"),
             QStringLiteral("--active")});
        const auto file_end = QStringLiteral(".nmconnection:");
        std::vector<std::string> names;
        for (const auto& line : active.output.split(QLatin1Char('\n'))) {
            // One made up in /run stands for a wg-quick tunnel, which is not NetworkManager's
            // to turn off.
            const auto end = line.indexOf(file_end);
            if (!line.startsWith(QStringLiteral("wireguard:")) || end < 0 ||
                line.startsWith(QStringLiteral("wireguard:/run/"))) {
                continue;
            }
            const auto other = line.mid(end + file_end.size());
            if (other == name) {
                continue;
            }
            const auto theirs = addresses(other);
            if (std::any_of(wanted.begin(), wanted.end(), [&](const QString& one) { return theirs.contains(one); })) {
                names.push_back(other.toStdString());
            }
        }
        return names;
    }

    std::string change(const std::string& on, const std::vector<std::string>& off) override {
        QStringList with_rights;
        for (const auto& tunnel : off) {
            const auto name = QString::fromStdString(tunnel);
            if (!managed(name)) {
                with_rights << QStringLiteral("wg-quick down %1").arg(name);
            } else if (const auto done = manage(QStringLiteral("down"), name); !done.empty()) {
                return done;
            }
        }
        const auto name = QString::fromStdString(on);
        const bool on_managed = !on.empty() && managed(name);
        if (!on.empty() && !on_managed) {
            with_rights << QStringLiteral("wg-quick up %1").arg(name);
        }
        if (!with_rights.isEmpty()) {
            // The names were checked by is_tunnel_name. Two minutes: this asks for a password.
            const auto done = run_command(
                QStringLiteral("pkexec"),
                {QStringLiteral("sh"), QStringLiteral("-c"), with_rights.join(QStringLiteral(" ; "))},
                120'000);
            if (done.code == 126 || done.code == 127) {
                return "Permission to switch tunnels was not given.";
            }
            if (done.code != 0) {
                return done.error.section(QLatin1Char('\n'), -1).toStdString();
            }
        }
        return on_managed ? manage(QStringLiteral("up"), name) : std::string{};
    }

private:
    /** Without the prefix length. */
    static QStringList addresses(const QString& name) {
        const auto shown = run_command(
            QStringLiteral("nmcli"),
            {QStringLiteral("-g"), QStringLiteral("ipv4.addresses"), QStringLiteral("connection"),
             QStringLiteral("show"), QStringLiteral("id"), name});
        QStringList out;
        for (const auto& one : shown.output.trimmed().split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            out << one.trimmed().section(QLatin1Char('/'), 0, 0);
        }
        return out;
    }

    static bool managed(const QString& name) {
        const auto type = run_command(
            QStringLiteral("nmcli"),
            {QStringLiteral("-g"), QStringLiteral("connection.type"), QStringLiteral("connection"),
             QStringLiteral("show"), QStringLiteral("id"), name});
        return type.code == 0 && type.output.trimmed() == QStringLiteral("wireguard");
    }

    static std::string manage(const QString& what, const QString& name) {
        const auto done = run_command(
            QStringLiteral("nmcli"),
            {QStringLiteral("connection"), what, QStringLiteral("id"), name},
            30'000);
        return done.code == 0 ? std::string{} : "NetworkManager: " + done.error.toStdString();
    }
};

#endif

class WstunnelCarrier : public TcpCarrier {
public:
    void start(const std::string& url, const std::string& secret) override {
        if (process_.running() && url == url_ && secret == secret_) {
            return;
        }
        stop();
        const auto program = find_program();
        if (program.isEmpty()) {
            throw std::runtime_error("VPN over TCP needs wstunnel, which this build does not have.");
        }
        QUdpSocket probe;
        if (!probe.bind(QHostAddress(QHostAddress::LocalHost), WireGuardPort)) {
            throw std::runtime_error(
                "Another program is using port " + std::to_string(WireGuardPort) +
                ". If wstunnel is already running, stop it.");
        }
        probe.close();

        const auto port = std::to_string(WireGuardPort);
        log_path_ = (std::filesystem::path(archstreamer_cache_directory()) / "wstunnel.log").string();
        std::error_code ignored;
        std::filesystem::create_directories(archstreamer_cache_directory(), ignored);
        // Left alone, wstunnel spends five minutes on one try to connect, and takes over a minute
        // to notice a connection that died with the network it was on.
        // The secret goes through the environment, where other users cannot read it. At more
        // than WARN, wstunnel writes it to its log.
        process_.start(
            {program.toStdString(), "--log-lvl", "WARN", "client", "--dns-resolver-prefer-ipv4",
             "--connection-retry-max-backoff", "10s", "--websocket-ping-frequency", "5s", "-L",
             "udp://127.0.0.1:" + port + ":127.0.0.1:" + port + "?timeout_sec=0", url},
            {{"WSTUNNEL_HTTP_UPGRADE_PATH_PREFIX", secret}, {"NO_COLOR", "true"}},
            {},
            log_path_);
        url_ = url;
        secret_ = secret;
        started_ = true;
    }

    std::string failure() override {
        if (!started_ || process_.running()) {
            return {};
        }
        std::ifstream log(log_path_);
        std::string line;
        std::string last;
        while (std::getline(log, line)) {
            if (!line.empty()) {
                last = line;
            }
        }
        if (const auto at = last.find(secret_); at != std::string::npos) {
            last.replace(at, secret_.size(), "…");
        }
        return "wstunnel stopped by itself." + (last.empty() ? std::string{} : " " + last);
    }

    void stop() override {
        process_.stop();
        started_ = false;
    }

private:
    static QString find_program() {
        const auto name = QStringLiteral("wstunnel");
        const auto beside = QStandardPaths::findExecutable(name, {QCoreApplication::applicationDirPath()});
        return beside.isEmpty() ? QStandardPaths::findExecutable(name) : beside;
    }

    ChildProcess process_;
    std::string url_;
    std::string secret_;
    std::string log_path_;
    bool started_ = false;
};

} // namespace

std::unique_ptr<TunnelControl> make_wireguard_tunnels() {
#ifdef _WIN32
    return std::make_unique<WindowsTunnels>();
#else
    return std::make_unique<LinuxTunnels>();
#endif
}

std::unique_ptr<TcpCarrier> make_wstunnel_carrier() {
    return std::make_unique<WstunnelCarrier>();
}

bool host_answers(const std::string& host, std::uint16_t port) {
    QTcpSocket socket;
    // A system proxy would answer in the host's place.
    socket.setProxy(QNetworkProxy::NoProxy);
    socket.connectToHost(QString::fromStdString(host), port);
    const bool answered = socket.waitForConnected(2'000);
    socket.abort();
    return answered;
}

#ifdef _WIN32

void save_wstunnel_secret(const std::string& secret) {
    QSettings settings("ArchStreamer", "ArchStreamer");
    if (secret.empty()) {
        settings.remove("connection/wstunnelSecret");
        return;
    }
    DATA_BLOB plain{static_cast<DWORD>(secret.size()), reinterpret_cast<BYTE*>(const_cast<char*>(secret.data()))};
    DATA_BLOB sealed{};
    // Only this Windows account can open it again.
    if (CryptProtectData(&plain, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &sealed) == 0) {
        throw std::runtime_error("Windows could not encrypt the wstunnel secret.");
    }
    const QByteArray bytes(reinterpret_cast<const char*>(sealed.pbData), static_cast<int>(sealed.cbData));
    LocalFree(sealed.pbData);
    settings.setValue("connection/wstunnelSecret", QString::fromLatin1(bytes.toBase64()));
}

std::string load_wstunnel_secret() {
    const QSettings settings("ArchStreamer", "ArchStreamer");
    auto bytes = QByteArray::fromBase64(settings.value("connection/wstunnelSecret").toString().toLatin1());
    if (bytes.isEmpty()) {
        return {};
    }
    DATA_BLOB sealed{static_cast<DWORD>(bytes.size()), reinterpret_cast<BYTE*>(bytes.data())};
    DATA_BLOB plain{};
    if (CryptUnprotectData(&sealed, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &plain) == 0) {
        return {};
    }
    const std::string secret(reinterpret_cast<const char*>(plain.pbData), plain.cbData);
    LocalFree(plain.pbData);
    return secret;
}

#else

namespace {

QString secret_path() {
    const QSettings settings("ArchStreamer", "ArchStreamer");
    return QFileInfo(settings.fileName()).absolutePath() + QStringLiteral("/wstunnel.secret");
}

} // namespace

void save_wstunnel_secret(const std::string& secret) {
    const auto path = secret_path();
    if (secret.empty()) {
        QFile::remove(path);
        return;
    }
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) ||
        !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner) ||
        file.write(secret.data(), static_cast<qint64>(secret.size())) != static_cast<qint64>(secret.size()) ||
        !file.commit()) {
        throw std::runtime_error("The wstunnel secret could not be saved.");
    }
}

std::string load_wstunnel_secret() {
    // The user's own, or else one an admin put in /etc/xdg/ArchStreamer for every account.
    // The other settings fall back to that directory by themselves.
    QFile file(QStandardPaths::locate(
        QStandardPaths::GenericConfigLocation, QStringLiteral("ArchStreamer/wstunnel.secret")));
    return file.open(QIODevice::ReadOnly) ? file.readAll().trimmed().toStdString() : std::string{};
}

#endif

} // namespace archstreamer::gui
