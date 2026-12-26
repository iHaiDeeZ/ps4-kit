// A small DNS client: the IPv4 address of a name, asked for at given servers over UDP. ps4_net.cpp asks this way when
// libSceNet's resolver has no answer; it also says why there is none, which that one's error code doesn't.
// Header only, and plain sockets: tests/dns/dns_test.cpp runs it on a PC.

#ifndef PS4_DNS_H
#define PS4_DNS_H

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <string>
#include <vector>

namespace ps4dns {

enum class Reply { Address, NoSuchName, NoAddress, Refused, NotOurs };

// The question for name's address, or nothing when it can't be a host name
inline std::vector<uint8_t> question(const std::string& name, uint16_t id) {
    std::vector<uint8_t> out = {uint8_t(id >> 8), uint8_t(id), 1, 0, 0, 1, 0, 0, 0, 0, 0, 0};  // (recursion wanted)
    size_t end = name.size();
    if (end && name[end - 1] == '.')
        end--;
    if (!end || end > 253)
        return {};
    for (size_t at = 0; at <= end;) {
        size_t dot = name.find('.', at);
        if (dot == std::string::npos || dot > end)
            dot = end;
        if (dot == at || dot - at > 63)
            return {};
        out.push_back(uint8_t(dot - at));
        out.insert(out.end(), name.begin() + long(at), name.begin() + long(dot));
        at = dot + 1;
    }
    out.insert(out.end(), {0, 0, 1, 0, 1});  // the root; an A record of the internet
    return out;
}

// Past the name at `at` (its labels, or a pointer to them); 0 when it runs out of the answer
inline size_t skipName(const uint8_t* data, size_t size, size_t at) {
    while (at < size) {
        const uint8_t length = data[at];
        if ((length & 0xC0) == 0xC0)
            return at + 2 <= size ? at + 2 : 0;
        if (length & 0xC0)
            return 0;
        at += size_t(length) + 1;
        if (!length)
            return at;
    }
    return 0;
}

// What an answer to `asked` says; the address (network byte order) in `address`
inline Reply read(const uint8_t* data, size_t size, const std::vector<uint8_t>& asked, uint32_t& address) {
    // its number, that it is an answer, and the same question (names in any case)
    if (size < asked.size() || memcmp(data, asked.data(), 2) || !(data[2] & 0x80) || data[4] || data[5] != 1)
        return Reply::NotOurs;
    for (size_t i = 12; i < asked.size(); i++) {
        const auto low = [](uint8_t c) { return c >= 'A' && c <= 'Z' ? uint8_t(c + 32) : c; };
        if (low(data[i]) != low(asked[i]))
            return Reply::NotOurs;
    }
    const int code = data[3] & 15;
    if (code)
        return code == 3 ? Reply::NoSuchName : Reply::Refused;
    size_t at = asked.size();
    for (int left = data[6] << 8 | data[7]; left > 0; left--) {  // (the aliases first, then the last one's addresses)
        at = skipName(data, size, at);
        if (!at || at + 10 > size)
            break;
        const int type = data[at] << 8 | data[at + 1], kind = data[at + 2] << 8 | data[at + 3];
        const size_t length = size_t(data[at + 8]) << 8 | data[at + 9];
        at += 10;
        if (at + length > size)
            break;
        if (type == 1 && kind == 1 && length == 4) {
            memcpy(&address, data + at, 4);
            if (address)  // (0.0.0.0: how some servers block a name)
                return Reply::Address;
        }
        at += length;
    }
    return Reply::NoAddress;
}

inline long long nowMs() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

// Asks all servers at once (network byte order) and takes the first address. False: why says what each did.
inline bool ask(const std::string& name, const uint32_t* servers, int count, uint32_t& address, std::string& why,
                int timeoutMs = 4000, uint16_t port = 53) {
    struct Server {
        int fd = -1;
        std::string text, result = "no answer";
        bool done = false;
    };
    timespec seed;
    clock_gettime(CLOCK_REALTIME, &seed);
    const std::vector<uint8_t> asked = question(name, uint16_t(seed.tv_nsec ^ seed.tv_nsec >> 16 ^ seed.tv_sec));
    if (asked.empty()) {
        why = "not a host name";
        return false;
    }
    std::vector<Server> all;
    for (int i = 0; i < count && i < 8; i++) {
        Server s;
        char text[32] = "";
        in_addr a{};
        a.s_addr = servers[i];
        inet_ntop(AF_INET, &a, text, sizeof(text));
        s.text = text;
        bool twice = false;
        for (const Server& other : all)
            twice |= other.text == s.text;
        if (!servers[i] || twice)
            continue;
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(port);
        to.sin_addr = a;
        s.fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (s.fd < 0 || fcntl(s.fd, F_SETFL, fcntl(s.fd, F_GETFL, 0) | O_NONBLOCK) < 0 ||
            connect(s.fd, reinterpret_cast<sockaddr*>(&to), sizeof(to))) {  // (connected: only its answers come)
            s.result = std::string("not reachable (") + strerror(errno) + ")";
            s.done = true;
        }
        all.push_back(s);
    }
    bool found = false;
    const long long start = nowMs();
    long long sendAt = start;
    for (size_t open = 1; open && !found;) {
        const long long now = nowMs();
        if (now - start >= timeoutMs)
            break;
        const bool sending = now >= sendAt;
        if (sending)
            sendAt = now + 1200;  // (a lost packet: again)
        std::vector<pollfd> wait;
        std::vector<Server*> who;
        for (Server& s : all) {
            if (s.done)
                continue;
            if (sending && send(s.fd, asked.data(), asked.size(), 0) < 0 && errno != EAGAIN && errno != ENOBUFS)
                s.result = std::string("not reachable (") + strerror(errno) + ")";  // (asked again: the network may return)
            wait.push_back({s.fd, POLLIN, 0});
            who.push_back(&s);
        }
        open = wait.size();
        if (!open)
            break;
        long long until = sendAt < start + timeoutMs ? sendAt : start + timeoutMs;
        if (poll(wait.data(), nfds_t(wait.size()), int(until > now ? until - now : 0)) <= 0)
            continue;
        bool any = false;
        for (size_t i = 0; i < wait.size() && !found; i++) {
            if (!wait[i].revents)
                continue;
            uint8_t data[1500];
            const ssize_t got = recv(wait[i].fd, data, sizeof(data), 0);
            if (got < 0) {
                if (errno != EAGAIN)
                    who[i]->result = std::string("not reachable (") + strerror(errno) + ")";
                continue;
            }
            const Reply reply = read(data, size_t(got), asked, address);
            if (reply == Reply::NotOurs)
                continue;
            any = true;
            found = reply == Reply::Address;
            who[i]->done = true;
            who[i]->result = reply == Reply::NoSuchName ? "no such name" : reply == Reply::NoAddress ? "no address for it" : "refused";
        }
        if (!any && !found) {  // (an error that stays readable must not spin)
            timespec rest{0, 10 * 1000 * 1000};
            nanosleep(&rest, nullptr);
        }
    }
    why = all.empty() ? "no DNS server is set" : "";
    for (Server& s : all) {
        if (s.fd >= 0)
            close(s.fd);
        why += (why.empty() ? "" : ", ") + s.text + ": " + s.result;
    }
    if (found)
        why.clear();
    return found;
}

}  // namespace ps4dns

#endif
