// Copyright 2026 Brawlback Team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>

#include <SFML/Network/TcpListener.hpp>
#include <SFML/Network/TcpSocket.hpp>
#include <fmt/format.h>
#include <gtest/gtest.h>

#include "Common/ScopeGuard.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/YouGameRoom.h"
#include "Core/Rollback/ReplayStream.h"

using namespace Orca::Net;
using namespace std::chrono_literals;

namespace
{
// .invalid never resolves, so no test here reaches a real server.
constexpr const char* OWN = "https://rooms.brawlback.invalid";

// The build's own room server for one scope.
class OwnSite
{
public:
  explicit OwnSite(std::string site) : m_old(SetOwnRoomSiteForTest(std::move(site))) {}
  ~OwnSite() { SetOwnRoomSiteForTest(std::move(m_old)); }

private:
  std::string m_old;
};

class ScopedEnv
{
public:
  ScopedEnv(const char* name, const std::string& value) : m_name(name), m_old(Orca::GetEnv(name))
  {
    Set(value);
  }
  ~ScopedEnv() { Set(m_old); }

private:
  void Set(const std::string& value)
  {
#ifdef _WIN32
    _putenv_s(m_name, value.c_str());
#else
    if (value.empty())
      unsetenv(m_name);
    else
      setenv(m_name, value.c_str(), 1);
#endif
  }
  const char* m_name;
  std::string m_old;
};

// The launcher's bridge: answers every request with a ticket for the room server at `ticket_url`.
class FakeBridge
{
public:
  explicit FakeBridge(const std::string& ticket_url)
  {
    EXPECT_EQ(m_listener.listen(0, sf::IpAddress::LocalHost), sf::Socket::Status::Done);
    m_listener.setBlocking(false);
    const std::string body =
        fmt::format(R"({{"ok":true,"result":{{"url":"{}","ticket":"fixture"}}}})", ticket_url);
    m_reply = fmt::format("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                          "Content-Length: {}\r\nConnection: close\r\n\r\n{}",
                          body.size(), body);
    m_thread = std::thread([this] { Run(); });
  }
  ~FakeBridge()
  {
    m_stop = true;
    m_thread.join();
  }
  std::string Url() const { return fmt::format("http://127.0.0.1:{}", m_listener.getLocalPort()); }
  int Requests() const { return m_requests; }

private:
  void Run()
  {
    while (!m_stop)
    {
      sf::TcpSocket socket;
      if (m_listener.accept(socket) != sf::Socket::Status::Done)
      {
        std::this_thread::sleep_for(1ms);
        continue;
      }
      socket.setBlocking(false);
      std::string request;
      while (!m_stop && !Complete(request))
      {
        std::array<char, 4096> buffer;
        size_t received = 0;
        const auto status = socket.receive(buffer.data(), buffer.size(), received);
        if (status != sf::Socket::Status::Done && status != sf::Socket::Status::NotReady)
          break;
        request.append(buffer.data(), received);
        std::this_thread::sleep_for(1ms);
      }
      ++m_requests;
      socket.setBlocking(true);
      (void)socket.send(m_reply.data(), m_reply.size());
    }
  }
  static bool Complete(const std::string& request)
  {
    constexpr std::string_view field = "Content-Length: ";
    const auto head = request.find("\r\n\r\n"), length = request.find(field);
    return head != std::string::npos && length != std::string::npos &&
           request.size() >= head + 4 + std::strtoul(&request[length + field.size()], nullptr, 10);
  }

  sf::TcpListener m_listener;
  std::string m_reply;
  std::atomic<bool> m_stop{false};
  std::atomic<int> m_requests{0};
  std::thread m_thread;
};

struct Opened
{
  std::string store;   // where the accepted site keeps its keyframes; empty: no ticket accepted
  std::string status;  // why the room ended, when it did
  int requests = 0;
};

// Opens a room as a player started by the launcher does: over its bridge, with this ORCA_SITE.
Opened OpenOverBridge(const std::string& orca_site, const std::string& ticket_url)
{
  FakeBridge bridge(ticket_url);
  const ScopedEnv url("YOUGAME_BRIDGE", bridge.Url());
  const ScopedEnv token("YOUGAME_TOKEN", "fixture");
  const ScopedEnv site("ORCA_SITE", orca_site);
  const ScopedEnv direct("ORCA_DIRECT", "0");
  RoomOptions options;
  options.room_code = "roomtest";
  options.compatibility = "test";
  YouGameRoom room(options);
  Opened opened;
  const auto until = std::chrono::steady_clock::now() + 10s;
  while (std::chrono::steady_clock::now() < until)
  {
    std::string ticket, error;
    if (room.FreshTicket(false, &ticket, &opened.store, &error))
      break;
    if (room.GetState() == RoomState::Ended)
    {
      opened.status = room.Status();
      break;
    }
    std::this_thread::sleep_for(5ms);
  }
  opened.requests = bridge.Requests();
  return opened;
}

bool WatchAllowed(const std::string& host, const std::string& origin)
{
  std::string error;
  return Rollback::ReplayStream::WatchSourceAllowed("wss://" + host + "/watch/abc123", origin,
                                                    false, &error);
}
}  // namespace

TEST(OrcaRoomSite, OwnServerIsAcceptedByItsExactAddress)
{
  const OwnSite own(OWN);
  for (const bool dev : {false, true})
  {
    EXPECT_EQ(ConfiguredRoomSite(OWN, dev), OWN);
    EXPECT_EQ(ConfiguredRoomSite(std::string(OWN) + "/", dev), OWN);
  }
  std::string base;
  EXPECT_EQ(TicketSite("", "wss://rooms.brawlback.invalid", &base), OWN);
  EXPECT_EQ(base, "wss://rooms.brawlback.invalid");
  EXPECT_EQ(TicketSite(OWN, "wss://rooms.brawlback.invalid/branch", &base), OWN);
  EXPECT_EQ(base, "wss://rooms.brawlback.invalid/branch");
  EXPECT_TRUE(WatchAllowed("rooms.brawlback.invalid", OWN));

  // A room on one server never takes a ticket or a watch link for the other.
  EXPECT_TRUE(TicketSite(OWN, "wss://rooms.yougame.co").empty());
  EXPECT_TRUE(TicketSite("https://yougame.co", "wss://rooms.brawlback.invalid").empty());
  EXPECT_FALSE(WatchAllowed("rooms.brawlback.invalid", "https://rooms.yougame.co"));
  EXPECT_FALSE(WatchAllowed("rooms.yougame.co", OWN));
  // YouGame's own servers still work.
  EXPECT_EQ(TicketSite("", "wss://rooms.yougame.co"), "https://yougame.co");
}

TEST(OrcaRoomSite, AnythingButTheExactAddressIsRefused)
{
  const OwnSite own(OWN);
  for (const std::string host :
       {"brawlback.invalid", "other.brawlback.invalid", "a.rooms.brawlback.invalid",
        "rooms.brawlback.invalid.evil.com", "xrooms.brawlback.invalid", "rooms.brawlback.invalid.",
        "Rooms.brawlback.invalid", "rooms.brawlback.invalid:8443", "rooms.brawlback.invalid:443",
        "user@rooms.brawlback.invalid", "rooms.brawlback.invalid@evil.com"})
  {
    SCOPED_TRACE(host);
    EXPECT_TRUE(ConfiguredRoomSite("https://" + host, false).empty());
    EXPECT_TRUE(ConfiguredRoomSite("https://" + host, true).empty());
    EXPECT_TRUE(TicketSite("", "wss://" + host).empty());
    // :443 names the same server, and the watch check compares ports itself.
    if (!host.ends_with(":443"))
      EXPECT_FALSE(WatchAllowed(host, "https://" + host));
  }
  EXPECT_TRUE(ConfiguredRoomSite("http://rooms.brawlback.invalid", false).empty());
  EXPECT_TRUE(ConfiguredRoomSite(std::string(OWN) + "/path", false).empty());
  EXPECT_TRUE(TicketSite("", "ws://rooms.brawlback.invalid").empty());
}

TEST(OrcaRoomSite, ABuildWithoutItsOwnServerRefusesIt)
{
  const OwnSite none("");
  EXPECT_TRUE(ConfiguredRoomSite(OWN, false).empty());
  EXPECT_TRUE(ConfiguredRoomSite("", false).empty());
  EXPECT_TRUE(ConfiguredRoomSite("/", false).empty());
  EXPECT_TRUE(TicketSite("", "wss://rooms.brawlback.invalid").empty());
  EXPECT_TRUE(TicketSite("", "wss://").empty());
  EXPECT_FALSE(WatchAllowed("rooms.brawlback.invalid", OWN));
}

// A build that names one of YouGame's rooms Workers still gets the site that Worker belongs to.
TEST(OrcaRoomSite, YouGamesOwnServersKeepTheirSite)
{
  for (const std::string name : {"", "-staging", "-staging-1"})
  {
    SCOPED_TRACE(name);
    const std::string host = "rooms" + name + ".yougame.co";
    const std::string site =
        name.empty() ? "https://yougame.co" : "https://" + name.substr(1) + ".yougame.co";
    const OwnSite own("https://" + host);
    EXPECT_EQ(RoomWorkerSite("https://" + host), site);
    EXPECT_EQ(TicketSite("", "wss://" + host), site);
    EXPECT_EQ(TicketSite(site, "wss://" + host), site);
  }
}

TEST(OrcaRoomSite, RoomOpensOnOurServerOverTheBridge)
{
  const std::string ours = "wss://rooms.brawlback.invalid", theirs = "wss://rooms.yougame.co";
  const std::string store = std::string(OWN) + "/api/orca/keyframes/roomtest";
  {
    const OwnSite own(OWN);
    // With or without ORCA_SITE, the ticket for our server is taken.
    EXPECT_EQ(OpenOverBridge(OWN, ours).store, store);
    EXPECT_EQ(OpenOverBridge("", ours).store, store);

    // Another ORCA_SITE ends the room before the launcher is asked for a ticket.
    const auto other = OpenOverBridge("https://rooms.other.invalid", ours);
    EXPECT_EQ(other.status, "No trusted YouGame ticket site");
    EXPECT_EQ(other.requests, 0);
    // A ticket for another server than ORCA_SITE is refused.
    EXPECT_EQ(OpenOverBridge(OWN, theirs).status, "YouGame sent no usable room ticket");
    EXPECT_EQ(OpenOverBridge(OWN, "wss://rooms.other.invalid").status,
              "YouGame sent no usable room ticket");
  }
  const OwnSite none("");
  EXPECT_EQ(OpenOverBridge(OWN, ours).status, "No trusted YouGame ticket site");
  EXPECT_EQ(OpenOverBridge("", ours).status, "YouGame sent no usable room ticket");
}
