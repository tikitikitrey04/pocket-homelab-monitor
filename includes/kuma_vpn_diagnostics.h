#pragma once

#include "esphome/core/log.h"
#include "esp_timer.h"
#include "microlink.h"
#include <atomic>
#include <cstdio>
#include <cstring>
extern "C" {
#include "lwip/ip4.h"
#include "lwip/netif.h"
#include "lwip/tcpip.h"
#include "wireguard.h"
#include "wireguardif.h"
}

namespace pocket_monitor {

static_assert(WIREGUARD_MAX_PEERS == CONFIG_ML_MAX_PEERS, "Diagnostic peer layout must match the pinned library");
static_assert(WIREGUARD_MAX_SRC_IPS == CONFIG_ML_PEER_ALLOWED_IPS, "Diagnostic range layout must match the pinned library");

// Read-only diagnostics for the PINNED v0.5.51 layout. No protected-member
// casts, vendor patches, key logging, routing changes or extra tasks/entities.
// Its public wireguardif_device() exposes the registered DERP callback context;
// ml_wg_mgr registers that context as the owning microlink_t. Obtain it only
// while visiting the live WG netif on tcpip_thread, never cache the handle.
class KumaVpnDiagnostics {
 public:
  void configure(const char *url) {
    const char *host = std::strstr(url, "://");
    if (!host) return;
    host += 3;
    char literal[16]{};
    size_t n = 0;
    while (host[n] && host[n] != ':' && host[n] != '/') {
      if (n == sizeof(literal) - 1) return;
      literal[n] = host[n];
      ++n;
    }
    configured_ = ip4addr_aton(literal, &target_) != 0;
    if (!configured_) ESP_LOGW("pocket.kuma.vpn", "Peer diagnostics require a numeric IPv4 Kuma host; HTTP configuration is unchanged.");
  }

  void request(const char *phase) {
    if (!configured_ || pending_) return;
    phase_ = phase;
    pending_ = true;
    warned_ = false;
    requested_ms_ = now_();
    if (tcpip_try_callback(capture_, this) != ERR_OK) {
      pending_ = false;
      ESP_LOGW("pocket.kuma.vpn", "Could not queue read-only TCP/IP snapshot.");
    }
  }

  void poll() {
    if (!done_.exchange(false, std::memory_order_acquire)) {
      if (pending_ && !warned_ && now_() - requested_ms_ > 2000) {
        warned_ = true;
        ESP_LOGW("pocket.kuma.vpn", "Snapshot waiting for TCP/IP thread for over 2 seconds.");
      }
      return;
    }
    pending_ = false;
    char target[16];
    ip4addr_ntoa_r(&target_, target, sizeof(target));
    const auto &s = snapshot_;
    ESP_LOGI("pocket.kuma.vpn", "%s: dst=%s route=%s source=%s wg=%s active=%u/%u netmaps=%u map_stale=%s home_derp=%u",
             phase_, target, s.route, s.source, s.wg ? "YES" : "NO", s.active,
             static_cast<unsigned>(WIREGUARD_MAX_PEERS), s.netmaps, s.map_stale ? "YES" : "NO", s.home_derp);
    for (unsigned i = 0; i < s.listed; ++i) print_peer_("peer", s.peers[i]);
    for (unsigned i = 0; i < s.parked_listed; ++i) print_peer_("parked", s.parked[i]);
    ESP_LOGI("pocket.kuma.vpn", "Kuma peer: present=%s parked=%s online=%s wg_peer=%s session=%s selected=%s peer_derp=%u",
             s.target.present ? "YES" : "NO", s.target_parked ? "YES" : "NO", s.target.online ? "YES" : "NO",
             s.target.wg_peer ? "YES" : "NO", s.target.session ? "UP" : "NOT_UP", path_(s.target), s.target.derp);
    if (s.target.present && s.target.path == 2 && s.home_derp && s.target.derp && s.home_derp != s.target.derp)
      ESP_LOGW("pocket.kuma.vpn", "DERP-selected peer has a different home region; pinned client has one relay connection. Longer TCP timeout may not fix this path.");
    if (s.wg && !s.target.present && s.netmaps && s.active >= WIREGUARD_MAX_PEERS)
      ESP_LOGW("pocket.kuma.vpn", "Kuma absent after a netmap with peer table full. Capture this evidence before proposing a peer-limit increase; max_peers is unchanged.");
  }

 private:
  struct Peer {
    char ip[16]{};
    unsigned derp{0};
    uint8_t path{0};  // 0=no WG entry; 1=UDP endpoint selected; 2=DERP selected.
    bool present{false}, online{false}, wg_peer{false}, session{false};
  };
  struct Snapshot {
    char route[12]{"NONE"}, source[16]{"-"};
    Peer peers[4]{}, parked[4]{}, target{};
    unsigned active{0}, listed{0}, parked_listed{0}, home_derp{0}, netmaps{0};
    bool wg{false}, map_stale{false}, target_parked{false};
  };
  static uint32_t now_() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }
  static const char *path_(const Peer &p) { return p.path == 1 ? "DIRECT" : p.path == 2 ? "DERP" : "NONE"; }
  static void print_peer_(const char *kind, const Peer &p) {
    ESP_LOGI("pocket.kuma.vpn", "%s=%s online=%s selected=%s session=%s peer_derp=%u",
             kind, p.ip, p.online ? "YES" : "NO", path_(p), p.session ? "UP" : "NOT_UP", p.derp);
  }
  static void capture_(void *context) {
    auto *self = static_cast<KumaVpnDiagnostics *>(context);
    Snapshot result;
    if (struct netif *route = ip4_route(&self->target_)) {
      std::snprintf(result.route, sizeof(result.route), "%c%c%u", route->name[0], route->name[1], route->num);
      ip4addr_ntoa_r(netif_ip4_addr(route), result.source, sizeof(result.source));
    }
    struct netif *iface;
    NETIF_FOREACH(iface) {
      if (iface->name[0] != 'w' || iface->name[1] != 'g' || !netif_is_up(iface)) continue;
      auto *device = wireguardif_device(iface);
      if (!device || !device->derp_output_fn || !device->derp_output_ctx) continue;
      auto *ml = static_cast<microlink_t *>(device->derp_output_ctx);
      result.wg = true;
      microlink_diag_t diag{};
      if (microlink_get_diag(ml, &diag) == ESP_OK) result.home_derp = diag.derp_home_region;
      result.netmaps = microlink_netmaps_applied(ml);
      result.map_stale = microlink_map_stale(ml);
      const uint32_t target = lwip_ntohl(ip4_addr_get_u32(&self->target_));
      for (int i = 0; i < microlink_get_peer_count(ml); ++i) {
        microlink_peer_info_t info{};
        if (microlink_get_peer_info(ml, i, &info) != ESP_OK) continue;
        Peer p;
        p.present = true; p.online = info.online; p.derp = info.derp_region;
        microlink_ip_to_str(info.vpn_ip, p.ip);
        // Match the same registered WG peer; never print its public/key fields.
        if (auto *wg_peer = peer_lookup_by_pubkey(device, info.public_key)) {
          p.wg_peer = true;
          p.session = wireguardif_peer_is_up(iface, wireguard_peer_index(device, wg_peer), nullptr, nullptr) == ERR_OK;
          p.path = (device->force_derp_output || ip_addr_isany(&wg_peer->ip) || wg_peer->port == 0) ? 2 : 1;
        }
        ++result.active;
        if (result.listed < 4) result.peers[result.listed++] = p;
        if (info.vpn_ip == target) result.target = p;
      }
      for (int i = 0; i < microlink_get_parked_peer_slots(ml); ++i) {
        microlink_parked_peer_info_t info{};
        if (microlink_get_parked_peer_info(ml, i, &info) != ESP_OK) continue;
        Peer p;
        microlink_ip_to_str(info.vpn_ip, p.ip); p.online = info.online;
        if (result.parked_listed < 4) result.parked[result.parked_listed++] = p;
        if (info.vpn_ip == target) result.target_parked = true;
      }
      break;
    }
    self->snapshot_ = result;
    self->done_.store(true, std::memory_order_release);
  }

  ip4_addr_t target_{};
  Snapshot snapshot_;
  std::atomic<bool> done_{false};
  const char *phase_{"snapshot"};
  uint32_t requested_ms_{0};
  bool configured_{false}, pending_{false}, warned_{false};
};

inline KumaVpnDiagnostics &kuma_vpn_diagnostics() { static KumaVpnDiagnostics instance; return instance; }

}  // namespace pocket_monitor
