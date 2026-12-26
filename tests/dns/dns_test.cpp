// runtime/ps4_net.cpp and ps4_dns.h on a PC (Linux), with servers of its own and a libSceNet that does as told:
//   g++ -std=c++20 -g -fsanitize=address,undefined tests/dns/dns_test.cpp -o /tmp/dns_test -lpthread && /tmp/dns_test
#include <stdio.h>
#include <stdlib.h>

#include <atomic>
#include <functional>
#include <thread>

#include "../../runtime/ps4_dns.h"

// the servers' port: 53 needs root
static uint16_t s_port = 0;
namespace ps4dns {
static bool askHere(const std::string& name, const uint32_t* servers, int count, uint32_t& address, std::string& why) {
    return ask(name, servers, count, address, why, 1800, s_port);
}
}  // namespace ps4dns
#define __real_getaddrinfo getaddrinfo
#define gethostbyname gethostbyname_here
#define ask askHere
static uint32_t s_servers[4];
static int s_serverCount = 0;
extern "C" int ps4_net_dns_servers(uint32_t* servers, int max);
#define PS4_NET_OWN_SERVERS  // (the kit's weak one can't be in the same file as this one)
#include "../../runtime/ps4_net.cpp"
extern "C" int ps4_net_dns_servers(uint32_t* servers, int max) {
    int n = 0;
    for (; n < s_serverCount && n < max; n++) servers[n] = s_servers[n];
    return n;
}
#undef ask

static int s_poolResult = 1, s_resolverResult = 1, s_startResult = -0x7fbefefe, s_pools = 0;
static uint32_t s_startAddress = 0;
extern "C" {
int sceSysmoduleLoadModuleInternal(uint32_t) { return 0; }
int sceNetInit(void) { return 0; }
int sceNetPoolCreate(const char*, int, int) { return s_pools++, s_poolResult; }
int sceNetResolverCreate(const char*, int, int) { return s_resolverResult; }
int sceNetResolverStartNtoa(int, const char*, uint32_t* address, int, int, int) { return *address = s_startAddress, s_startResult; }
int sceNetResolverDestroy(int) { return 0; }
}

using Bytes = std::vector<uint8_t>;
using Answer = std::function<std::vector<Bytes>(const Bytes&, int nth)>;

struct Server {  // on 127.0.0.<last>
    int fd;
    std::atomic<bool> stop{false};
    std::atomic<int> asked{0};
    std::thread thread;
    Server(int last, Answer answer) {
        fd = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in at{};
        at.sin_family = AF_INET;
        at.sin_port = htons(s_port);
        at.sin_addr.s_addr = htonl(0x7F000000 | last);
        if (bind(fd, reinterpret_cast<sockaddr*>(&at), sizeof(at))) perror("bind"), exit(2);
        if (!s_port) {
            socklen_t n = sizeof(at);
            getsockname(fd, reinterpret_cast<sockaddr*>(&at), &n);
            s_port = ntohs(at.sin_port);
        }
        thread = std::thread([this, answer] {
            while (!stop) {
                pollfd p{fd, POLLIN, 0};
                if (poll(&p, 1, 20) <= 0) continue;
                Bytes data(600);
                sockaddr_in from{};
                socklen_t n = sizeof(from);
                const ssize_t got = recvfrom(fd, data.data(), data.size(), 0, reinterpret_cast<sockaddr*>(&from), &n);
                if (got <= 0) continue;
                data.resize(size_t(got));
                for (const Bytes& b : answer(data, ++asked))
                    sendto(fd, b.data(), b.size(), 0, reinterpret_cast<sockaddr*>(&from), n);
            }
        });
    }
    ~Server() { stop = true, thread.join(), close(fd); }
};

static Bytes reply(Bytes q, int code, const std::vector<Bytes>& records) {
    q[2] = 0x81, q[3] = uint8_t(0x80 | code), q[7] = uint8_t(records.size());
    for (const Bytes& r : records) q.insert(q.end(), r.begin(), r.end());
    return q;
}
static Bytes record(int type, Bytes data) {  // named by a pointer to the question
    Bytes r = {0xC0, 12, 0, uint8_t(type), 0, 1, 0, 0, 0, 60, 0, uint8_t(data.size())};
    r.insert(r.end(), data.begin(), data.end());
    return r;
}
static const Bytes ALIAS = record(5, {3, 'c', 'd', 'n', 4, 't', 'e', 's', 't', 0}), HERE = record(1, {192, 0, 2, 7});

static int s_failed = 0;
static void check(const char* what, bool ok, const std::string& seen = "") {
    printf("%s %s%s%s\n", ok ? "ok  " : "FAIL", what, seen.empty() ? "" : ": ", seen.c_str());
    s_failed += !ok;
}
static uint32_t local(int last) { return htonl(0x7F000000 | last); }

int main() {
    Server good(2, [](const Bytes& q, int) { return std::vector<Bytes>{reply(q, 0, {ALIAS, HERE})}; });
    Server none(3, [](const Bytes& q, int) { return std::vector<Bytes>{reply(q, 3, {})}; });
    Server refuses(4, [](const Bytes& q, int) { return std::vector<Bytes>{reply(q, 2, {})}; });
    Server silent(5, [](const Bytes&, int) { return std::vector<Bytes>{}; });
    Server second(6, [](const Bytes& q, int nth) { return nth % 2 ? std::vector<Bytes>{} : std::vector<Bytes>{reply(q, 0, {HERE})}; });
    Server liar(7, [](const Bytes& q, int) {  // another's answer, rubbish, a cut one, then the right one
        Bytes other = reply(q, 0, {record(1, {6, 6, 6, 6})});
        other[0] ^= 1;
        Bytes name = reply(q, 0, {record(1, {6, 6, 6, 6})});
        name[13] ^= 1;
        return std::vector<Bytes>{other, name, Bytes{1, 2, 3}, reply(q, 0, {ALIAS, HERE})};
    });
    Server blocks(8, [](const Bytes& q, int) { return std::vector<Bytes>{reply(q, 0, {record(1, {0, 0, 0, 0})})}; });
    // (nobody on 127.0.0.9)
    struct Case { const char* what; std::vector<int> servers; bool found; const char* why; int most; } cases[] = {
        {"an alias, then its address", {2}, true, "", 300},
        {"no such name", {3}, false, "127.0.0.3: no such name", 300},
        {"a server that fails", {4}, false, "127.0.0.4: refused", 300},
        {"no answer at all", {5}, false, "127.0.0.5: no answer", 2300},
        {"the second question is answered", {6}, true, "", 1700},
        {"others' answers are left alone", {7}, true, "", 300},
        {"a blocked name (0.0.0.0)", {8}, false, "127.0.0.8: no address for it", 300},
        {"one silent, one good", {5, 2}, true, "", 300},
        {"one says no, one knows it", {3, 6}, true, "", 1700},
        {"all say no: not waited for", {3, 4}, false, "127.0.0.3: no such name, 127.0.0.4: refused", 300},
        {"nobody there", {9}, false, "127.0.0.9: not reachable (Connection refused)", 2300},
        {"the same server twice", {3, 3}, false, "127.0.0.3: no such name", 300},
        {"no server", {}, false, "no DNS server is set", 100},
    };
    for (const Case& c : cases) {
        std::vector<uint32_t> servers;
        for (int last : c.servers) servers.push_back(local(last));
        uint32_t address = 0;
        std::string why;
        const long long t = ps4dns::nowMs();
        const bool found = ps4dns::askHere("Www.Example.test", servers.data(), int(servers.size()), address, why);
        const long long took = ps4dns::nowMs() - t;
        check(c.what, found == c.found && why == c.why && took <= c.most && (!found || address == htonl(0xC0000207)),
              (found ? "found" : why) + ", " + std::to_string(took) + " ms");
    }
    for (const char* bad : {"", ".", "a..b", "a.", "-", "aaaaaaaaaabbbbbbbbbbccccccccccddddddddddeeeeeeeeeeffffffffffgggg.com"})
        check((std::string("a name's form: \"") + bad + "\"").c_str(),
              ps4dns::question(bad, 1).empty() == (std::string(bad) != "a." && std::string(bad) != "-"));

    // answers changed at random: read never leaves them (the sanitizers say)
    const Bytes asked = ps4dns::question("www.example.test", 77), whole = reply(asked, 0, {ALIAS, HERE, ALIAS, HERE});
    srand(1);
    for (int i = 0; i < 300000; i++) {
        Bytes b = whole;
        for (int n = rand() % 6; n >= 0; n--) b[size_t(rand()) % b.size()] = uint8_t(rand());
        b.resize(size_t(rand()) % (b.size() + 1));
        Bytes exact(b);
        exact.shrink_to_fit();
        uint32_t address = 0;
        ps4dns::read(exact.data(), exact.size(), asked, address);
    }
    check("300000 broken answers", true);

    // the whole way
    char text[64] = "", why[300] = "";
    s_servers[0] = local(2), s_serverCount = 1;
    check("the PS4's resolver fails, its server knows", ps4_net_resolve("one.test", text, sizeof text) && !strcmp(text, "192.0.2.7"), text);
    s_servers[0] = local(3);
    check("kept", ps4_net_resolve("one.test", text, sizeof text));
    check("nobody knows it", !ps4_net_resolve("two.test", text, sizeof text) && ps4_net_why("two.test", why, sizeof why), why);
    check("a name without a dot isn't asked for", !ps4_net_resolve("two", text, sizeof text) && ps4_net_why("two", why, sizeof why) && !strstr(why, "directly"), why);
    addrinfo* list = nullptr;
    check("getaddrinfo says no such name", __wrap_getaddrinfo("two.test", "443", nullptr, &list) == EAI_NONAME);
    s_startResult = 0, s_startAddress = htonl(0xC0000208);
    check("the PS4's resolver knows it", ps4_net_resolve("three.test", text, sizeof text) && !strcmp(text, "192.0.2.8") && !ps4_net_why("three.test", why, sizeof why), text);
    check("getaddrinfo", !__wrap_getaddrinfo("three.test", "443", nullptr, &list) && list);
    if (list) freeaddrinfo(list);
    s_serverCount = 0, s_resolverResult = -5;
    check("no resolver", !ps4_net_resolve("four.test", text, sizeof text) && ps4_net_why("four.test", why, sizeof why), why);
    const uint32_t at = local(2);
    check("at given servers only", ps4_net_resolve_at("four.test", &at, 1, text, sizeof text, why, sizeof why) && !strcmp(text, "192.0.2.7"));
    printf("%s\n", s_failed ? "FAILED" : "all passed");
    return s_failed != 0;
}
