// Choosing how the client reaches the host: Direct stays out of the way, a tunnel counts
// only once the system says it is on, and a switch that fails goes back.
#include "client/host_connection.hpp"
#include "common/pairing.hpp"

#include <algorithm>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace archstreamer;

namespace {

void require(bool ok, const std::string& what) {
    if (!ok) {
        throw std::runtime_error(what);
    }
}

struct World {
    std::set<std::string> on;
    std::set<std::string> known{"Home", "HomeUDP", "HomeTCP"};
    std::vector<std::string> events;
    std::string unavailable;
    std::string refusal;
    std::string carrier_failure;
    std::string raised;
    /** Tunnels the system would not leave on beside another. */
    std::set<std::string> exclusive;
    bool host_at_home = true;
    bool host_on_vpn = true;
    std::set<std::thread::id> carrier_threads;
};

class FakeTunnels : public TunnelControl {
public:
    explicit FakeTunnels(World& world) : world_(world) {}
    std::string unavailable() override { return world_.unavailable; }
    bool is_on(const std::string& tunnel) override { return world_.on.contains(tunnel); }
    std::vector<std::string> in_the_way(const std::string& tunnel) override {
        std::vector<std::string> out;
        for (const auto& name : world_.on) {
            if (name != tunnel && world_.exclusive.contains(name)) out.push_back(name);
        }
        return out;
    }
    std::string change(const std::string& on, const std::vector<std::string>& off) override {
        std::string event = "change";
        for (const auto& name : off) event += " -" + name;
        if (!on.empty()) event += " +" + on;
        world_.events.push_back(event);
        if (!world_.refusal.empty()) return world_.refusal;
        for (const auto& name : off) world_.on.erase(name);
        if (world_.known.contains(on)) world_.on.insert(on);
        return {};
    }

private:
    World& world_;
};

class FakeCarrier : public TcpCarrier {
public:
    explicit FakeCarrier(World& world) : world_(world) {}
    void start(const std::string&, const std::string&) override {
        world_.carrier_threads.insert(std::this_thread::get_id());
        if (!running_) world_.events.push_back("carry");
        running_ = true;
    }
    std::string failure() override { return world_.carrier_failure; }
    void stop() override {
        if (running_) world_.events.push_back("stop carrying");
        running_ = false;
    }

private:
    World& world_;
    bool running_ = false;
};

HostRoute route(ConnectionType type) {
    HostRoute out{"192.168.1.4", "", {}};
    out.settings = {type, "10.9.0.2", "Home", "HomeUDP", "HomeTCP", "wss://vpn.example.com:443", "abc"};
    return out;
}

struct Client {
    World world;
    std::vector<std::string> statuses;
    HostConnection connection{
        std::make_unique<FakeTunnels>(world),
        std::make_unique<FakeCarrier>(world),
        {
            [this](const std::string& host, std::uint16_t) {
                return host == "10.9.0.2" ? world.host_on_vpn && !world.on.empty() : world.host_at_home;
            },
            [this] { return world.raised; },
            [this](const std::string& name) { world.raised = name; },
            [](const std::string&) {},
        },
        {std::chrono::milliseconds(60), std::chrono::milliseconds(60), std::chrono::milliseconds(60),
         std::chrono::milliseconds(2)}};

    void reach(ConnectionType type) {
        connection.reach(route(type), 45555, [this](const std::string& s) { statuses.push_back(s); });
    }
    std::string refused(ConnectionType type) {
        try {
            reach(type);
        } catch (const std::exception& error) {
            return error.what();
        }
        return {};
    }
    HostConnection::Switched switch_over(ConnectionType from, ConnectionType to) {
        return connection.switch_over(
            route(from), route(to), 45555, [this](const std::string& s) { statuses.push_back(s); });
    }
};

bool has(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

void test_direct_does_nothing() {
    Client client;
    client.world.on = {"Home"};
    client.reach(ConnectionType::Direct);
    require(client.world.events.empty(), "Direct touches no tunnel it did not turn on");
    require(client.statuses.empty(), "Direct says nothing new");
    require(client.world.on.contains("Home"), "a tunnel the user runs stays on");
}

void test_reaching_each_type() {
    using Events = std::vector<std::string>;
    Client client;
    client.reach(ConnectionType::Vpn443);
    require(client.world.events == Events{"change +HomeUDP"}, "the tunnel is turned on");
    require(client.world.raised == "HomeUDP", "and remembered");
    client.world.events.clear();
    client.reach(ConnectionType::Vpn443);
    require(client.world.events.empty(), "a tunnel that is on already needs no question");

    client.reach(ConnectionType::VpnTcp);
    require(
        client.world.events == Events{"carry", "change -HomeUDP +HomeTCP"},
        "the carrier runs first, and both tunnels change in one go");
    client.world.events.clear();
    client.reach(ConnectionType::Direct);
    require(
        client.world.events == Events{"stop carrying", "change -HomeTCP"},
        "Direct turns off what this client turned on");
    require(client.world.raised.empty(), "and forgets it");
}

void test_a_tunnel_must_really_be_on() {
    Client client;
    client.world.known = {"Home"};
    client.world.on = {"Home"};
    const auto why = client.refused(ConnectionType::Vpn443);
    require(has(why, "did not turn on \"HomeUDP\""), "an unknown name is reported: " + why);
    require(client.world.raised.empty(), "and not remembered as on");

    client.world.refusal = "You said no.";
    require(has(client.refused(ConnectionType::Vpn443), "You said no."), "the reason is passed on");
}

void test_by_hand() {
    Client client;
    client.world.unavailable = "Not from here.";
    require(has(client.refused(ConnectionType::Vpn), "was not turned on"), "gives up in the end");
    require(client.world.events.empty(), "without trying to change tunnels");
    require(has(client.statuses.front(), "Turn on \"Home\" yourself"), "says what to do");
    client.world.on = {"Home"};
    client.reach(ConnectionType::Vpn);
    require(client.world.raised.empty(), "a tunnel turned on by hand is the user's");
}

void test_switching() {
    Client client;
    client.reach(ConnectionType::Vpn443);
    auto done = client.switch_over(ConnectionType::Vpn443, ConnectionType::VpnTcp);
    require(done.problem.empty() && done.route.settings.type == ConnectionType::VpnTcp, "it switches");
    require(client.world.on == std::set<std::string>{"HomeTCP"}, "to the one tunnel");

    client.world.known.erase("HomeUDP");
    done = client.switch_over(ConnectionType::VpnTcp, ConnectionType::Vpn443);
    require(done.route.settings.type == ConnectionType::VpnTcp, "it goes back");
    require(has(done.problem, "did not turn on \"HomeUDP\""), "and says why: " + done.problem);
    require(client.world.on == std::set<std::string>{"HomeTCP"}, "with the old tunnel on again");

    client.world.host_at_home = false;
    done = client.switch_over(ConnectionType::VpnTcp, ConnectionType::Direct);
    require(has(done.problem, "only works on its own network"), "Direct away from home: " + done.problem);
    require(client.world.on == std::set<std::string>{"HomeTCP"}, "goes back to the tunnel as well");

    client.world.host_on_vpn = false;
    bool threw = false;
    try {
        (void)client.switch_over(ConnectionType::VpnTcp, ConnectionType::Vpn);
    } catch (const std::exception&) {
        threw = true;
    }
    require(threw, "when neither works it fails");
}

void test_leaving_a_tunnel_turned_on_by_hand() {
    Client client;
    client.world.on = {"HomeTCP"};
    const auto done = client.switch_over(ConnectionType::VpnTcp, ConnectionType::Direct);
    require(done.problem.empty(), "Direct works at home: " + done.problem);
    require(client.world.on.empty(), "once that tunnel is off");
}

void test_a_tunnel_nobody_told_us_about() {
    using Events = std::vector<std::string>;
    Client client;
    client.world.known.insert("Mine");
    client.world.exclusive = {"Mine"};
    client.world.on = {"Mine", "Work"};
    client.reach(ConnectionType::VpnTcp);
    require(
        client.world.events == Events{"carry", "change -Mine +HomeTCP"},
        "what is in the way goes off in the same step, the rest stays");

    client.world.events.clear();
    client.world.on = {"Mine", "HomeTCP"};
    client.reach(ConnectionType::VpnTcp);
    require(client.world.events.empty(), "beside a tunnel that is on already, it is not in the way");
}

void test_a_failed_tunnel_leaves_the_users_own_on() {
    Client client;
    client.world.known = {"Mine"};
    client.world.exclusive = {"Mine"};
    client.world.on = {"Mine"};
    const auto why = client.refused(ConnectionType::VpnTcp);
    require(has(why, "did not turn on \"HomeTCP\""), "the first reason is given: " + why);
    require(client.world.on == std::set<std::string>{"Mine"}, "the user's tunnel is back");

    client.world.events.clear();
    client.world.refusal = "You said no.";
    (void)client.refused(ConnectionType::VpnTcp);
    require(
        client.world.events == std::vector<std::string>{"carry", "change -Mine +HomeTCP", "stop carrying"},
        "one that never went off is left alone");

    client.world.refusal.clear();
    client.world.known.insert("HomeTCP");
    client.world.host_on_vpn = false;
    (void)client.refused(ConnectionType::VpnTcp);
    require(client.world.on == std::set<std::string>{"HomeTCP"}, "a host that is off is no reason to go back");
}

void test_going_back_to_the_users_own_tunnel() {
    using Events = std::vector<std::string>;
    Client client;
    client.world.known.insert("Mine");
    client.world.exclusive = {"Mine"};
    client.world.on = {"Mine"};
    client.world.host_on_vpn = false;
    auto done = client.switch_over(ConnectionType::Direct, ConnectionType::VpnTcp);
    require(done.route.settings.type == ConnectionType::Direct && !done.problem.empty(), "it goes back");
    require(
        client.world.events == Events{"carry", "change -Mine +HomeTCP", "stop carrying", "change -HomeTCP +Mine"},
        "to the tunnel Direct ran through");
    require(client.world.on == std::set<std::string>{"Mine"}, "which is on again");
    require(client.world.raised.empty(), "and is still the user's");

    client.world.events.clear();
    client.world.on.clear();
    done = client.switch_over(ConnectionType::Direct, ConnectionType::VpnTcp);
    require(client.world.on.empty(), "one from an earlier switch is not turned on");
}

void test_asking_before_the_game_is_interrupted() {
    Client client;
    client.world.on = {"HomeUDP"};
    client.world.unavailable = "Not from here.";
    const auto udp = route(ConnectionType::Vpn443);
    require(has(client.connection.switch_problem(udp, route(ConnectionType::VpnTcp)), "Not from here."), "refused");
    require(has(client.connection.switch_problem(udp, route(ConnectionType::Direct)), "Not from here."), "refused");
    auto nameless = route(ConnectionType::VpnTcp);
    nameless.settings.tcp_tunnel.clear();
    require(!client.connection.switch_problem(udp, nameless).empty(), "missing details are found first");
    client.world.unavailable.clear();
    require(client.connection.switch_problem(udp, route(ConnectionType::VpnTcp)).empty(), "fine otherwise");
    require(client.world.events.empty(), "asking changes nothing");
}

void test_carrier() {
    Client client;
    client.world.carrier_failure = "Port in use.";
    client.world.host_on_vpn = false;
    require(client.refused(ConnectionType::VpnTcp) == "Port in use.", "its failure is the reason given");
    std::thread([&] { (void)client.refused(ConnectionType::VpnTcp); }).join();
    require(client.world.carrier_threads.size() == 1, "one thread starts it, whoever calls");
    require(!client.world.carrier_threads.contains(std::this_thread::get_id()), "and not a caller's");
}

void test_cancel() {
    Client client;
    client.world.host_on_vpn = false;
    client.connection.cancel();
    require(client.refused(ConnectionType::Vpn) == "Cancelled.", "a closing window does not wait");
}

void test_names_and_links() {
    for (const auto* bad : {"", "a b", "a\"b", "a&b", "a;b", "$(x)", "../x", "-x", ".x", "a%b"}) {
        require(!is_tunnel_name(bad), std::string("refused as a name: ") + bad);
    }
    require(!is_tunnel_name(std::string(33, 'a')), "too long");
    require(is_tunnel_name("wg-udp443") && is_tunnel_name("HomeTCP"), "ordinary names");

    ConnectionSettings current;
    current.type = ConnectionType::Vpn;
    current.vpn_tunnel = "Mine";
    const auto next = apply_connection_link(
        current, "archstreamer://connection?v=1&host=10.9.0.2&tcp=HomeTCP&ws=wss%3A%2F%2Fvpn.example.com%3A443&secret=a%2Bb");
    require(next.has_value(), "a link is read");
    require(next->host_address == "10.9.0.2" && next->tcp_tunnel == "HomeTCP", "its fields");
    require(next->wstunnel_url == "wss://vpn.example.com:443" && next->wstunnel_secret == "a+b", "decoded");
    require(next->vpn_tunnel == "Mine" && next->type == ConnectionType::Vpn, "the rest is kept");
    require(!apply_connection_link(current, "archstreamer://pair?ip=1.2.3.4").has_value(), "not a pairing code");

    const auto pair = parse_pair_uri("archstreamer://pair?v=1&ip=192.168.1.9&port=5000&token=a%20b&rh=h&rp=7");
    require(pair && pair->ip == "192.168.1.9" && pair->port == 5000 && pair->token == "a b" && pair->relay_port == 7,
        "pairing codes still read as before");
    for (const auto type : ConnectionTypes) {
        require(connection_type_from_id(connection_type_id(type)) == type, "ids round trip");
    }
    require(connection_type_from_id("new") == ConnectionType::Direct, "unknown is Direct");
}

} // namespace

int main() {
    const std::map<std::string, void (*)()> tests{
        {"direct", test_direct_does_nothing},
        {"each type", test_reaching_each_type},
        {"really on", test_a_tunnel_must_really_be_on},
        {"by hand", test_by_hand},
        {"switching", test_switching},
        {"left by hand", test_leaving_a_tunnel_turned_on_by_hand},
        {"not told about", test_a_tunnel_nobody_told_us_about},
        {"own stays on", test_a_failed_tunnel_leaves_the_users_own_on},
        {"back to the user's", test_going_back_to_the_users_own_tunnel},
        {"asking first", test_asking_before_the_game_is_interrupted},
        {"carrier", test_carrier},
        {"cancel", test_cancel},
        {"names and links", test_names_and_links},
    };
    int failed = 0;
    for (const auto& [name, test] : tests) {
        try {
            test();
        } catch (const std::exception& error) {
            std::cerr << name << ": " << error.what() << '\n';
            ++failed;
        }
    }
    std::cout << tests.size() - failed << " of " << tests.size() << " passed\n";
    return failed == 0 ? 0 : 1;
}
