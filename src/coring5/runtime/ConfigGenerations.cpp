#include "coring5/runtime/ConfigGenerations.hpp"

#include "coring5/handlers/StaticFileRoot.hpp"
#include "coring5/runtime/Mailbox.hpp"
#include "coring5/runtime/TlsConfig.hpp"
#include <algorithm>
#include <cassert>
#include <type_traits>

namespace Coring5 {

namespace {

// Charge capacity, including headroom for C++ allocation and map metadata.
// Shared backing can satisfy multiple reservations. These are admission
// credits, not measurements of heap usage or duplicated backing allocations.
class Reservation {
public:
  void add(uint64_t size, uint64_t count = 1) noexcept {
    if (size != 0 &&
        count > (ConfigGenerations::kByteCapacity - bytes_) / size) {
      full_ = true;
    } else {
      bytes_ += size * count;
    }
  }

  void string(const std::string &value) noexcept {
    add(value.capacity());
    add(kAllocation);
  }

  [[nodiscard]] uint64_t bytes() const noexcept {
    return full_ ? ConfigGenerations::kByteCapacity + 1 : bytes_;
  }

  static constexpr uint64_t kAllocation = 64;
  static constexpr uint64_t kNode = 4 * sizeof(void *) + kAllocation;

private:
  uint64_t bytes_{};
  bool full_{};
};

template <typename Routes, typename Visit>
void visit_actions(Routes &routes, const Visit &visit) {
  for (auto &[name, set] : routes) {
    for (auto &host : set.vhosts) {
      for (auto *paths : {&host.exact, &host.prefix}) {
        for (auto &[path, action] : *paths) {
          visit(path, action);
        }
      }
    }
  }
}

// The public control block can be weak-locked. Its deleter holds one strong
// reference to a private owner, with no weak observers of that owner. Once
// the last public reference drops, the private count can only fall to the
// registry's sole reference, and destruction stays with the registry.
template <typename T> struct ConfigLoan {
  using Owner = std::shared_ptr<const std::shared_ptr<const T>>;
  Owner owner;
  void operator()(const T *) noexcept { owner.reset(); }
};

template <typename T, typename Anchor>
std::shared_ptr<const T> lend(std::shared_ptr<const T> backing,
                              Anchor &anchor) {
  auto owner =
      std::make_shared<const std::shared_ptr<const T>>(std::move(backing));
  auto loan = std::shared_ptr<const T>(owner->get(), ConfigLoan<T>{owner});
  anchor = std::move(owner);
  return loan;
}

template <typename T>
std::shared_ptr<const T>
route_backing(const std::shared_ptr<const T> &resource) {
  const auto *loan = std::get_deleter<ConfigLoan<T>>(resource);
  if (loan && loan->owner->get() == resource.get()) {
    // Reuse verified backing without inheriting the older generation's loan.
    return *loan->owner;
  }
  if constexpr (std::is_same_v<T, std::string>) {
    // Preserve visible spare capacity in independent storage.
    auto copy = std::make_shared<std::string>(*resource);
    copy->reserve(resource->capacity());
    return copy;
  } else {
    return std::make_shared<const T>(*resource);
  }
}

} // namespace

void ConfigGenerations::Record::pin_routes(RouteSets &route_sets) {
  const auto pin = [this](auto &resource) {
    if (resource) {
      auto backing = route_backing(resource);
      resource = lend(std::move(backing), routes.emplace_back());
    }
  };
  visit_actions(route_sets, [&pin](const auto &, auto &action) {
    if (auto *respond = std::get_if<RespondRoute>(&action)) {
      pin(respond->text);
    } else if (auto *redirect = std::get_if<RedirectRoute>(&action)) {
      pin(redirect->text);
    } else if (auto *file = std::get_if<StaticRoute>(&action)) {
      pin(file->options);
    }
  });
}

uint64_t ConfigGenerations::reservation(const ParsedConfig &parsed) {
  Reservation bytes;
  constexpr auto allocation = Reservation::kAllocation;
  constexpr auto node = Reservation::kNode;
  bytes.add(sizeof(ConfigSnapshot) + sizeof(StaticRoots) +
            sizeof(ListenerReload) + sizeof(PreparedTls) + 14 * allocation);
  bytes.add(sizeof(ReloadWorker), parsed.runtime.workers);
  bytes.add(allocation, parsed.runtime.workers);
  bytes.add(2 * sizeof(ListenerId), kMaxListenersPerWorker);
  bytes.add(sizeof(ListenerSpec) + sizeof(ListenerReuse) +
                2 * sizeof(ListenerId) +
                sizeof(FdOwner) * parsed.runtime.workers,
            parsed.listeners.size());
  for (const auto &listener : parsed.listeners) {
    bytes.string(listener.name);
    bytes.string(listener.address);
    bytes.string(listener.route);
    bytes.string(listener.upstream);
    bytes.string(listener.tls);
  }
  bytes.add(sizeof(UpstreamSpec), parsed.upstreams.size());
  for (const auto &spec : parsed.upstreams) {
    bytes.string(spec.name);
    bytes.add(sizeof(Endpoint), spec.backends.capacity());
    bytes.add(UpstreamPool::prepare_entry_reservation(spec) + 3 * allocation,
              parsed.runtime.workers);
  }
  bytes.add(sizeof(RouteSets::value_type) + node, parsed.routes.size());
  for (const auto &[name, set] : parsed.routes) {
    bytes.string(name);
    bytes.add(sizeof(VirtualHost), set.vhosts.capacity());
    bytes.add(sizeof(decltype(set.hosts)::value_type) + node, set.hosts.size());
    for (const auto &[host, index] : set.hosts) {
      bytes.string(host);
    }
  }
  visit_actions(parsed.routes, [&bytes](const auto &path, const auto &action) {
    bytes.add(sizeof(PathRoutes::value_type) + node);
    bytes.string(path);
    // Control anchor plus its owning vector (whose capacity can grow).
    bytes.add(3 * sizeof(std::shared_ptr<const void>) + 2 * allocation);
    if (const auto *respond = std::get_if<RespondRoute>(&action);
        respond && respond->text) {
      bytes.add(sizeof(std::string) + allocation);
      bytes.string(*respond->text);
    } else if (const auto *redirect = std::get_if<RedirectRoute>(&action);
               redirect && redirect->text) {
      bytes.add(sizeof(std::string) + allocation);
      bytes.string(*redirect->text);
    } else if (const auto *file = std::get_if<StaticRoute>(&action)) {
      // Allow one directory and preparation-set node per static route.
      bytes.add(sizeof(decltype(StaticRoots::directories)::value_type) +
                sizeof(std::string_view) + 2 * node);
      bytes.string(file->root);
      bytes.string(file->root);
      if (file->options) {
        bytes.add(sizeof(StaticFileOptions) + 2 * allocation);
        bytes.string(file->options->index);
        bytes.add(sizeof(std::string), file->options->try_files.capacity());
        for (const auto &name : file->options->try_files) {
          bytes.string(name);
        }
      }
    } else if (const auto *proxy = std::get_if<ProxyRoute>(&action)) {
      bytes.string(proxy->upstream);
    }
  });
  const auto files = [&bytes](const CertificateFiles &spec) {
    bytes.string(spec.cert_file);
    bytes.string(spec.key_file);
  };
  bytes.add(sizeof(CertificateSetSpec), parsed.certificate_sets.capacity());
  for (const auto &set : parsed.certificate_sets) {
    bytes.add(sizeof(OpenSslCertificateSet) +
              sizeof(decltype(PreparedTls::sets)::value_type) +
              sizeof(std::shared_ptr<const OpenSslCertificateSet>) + node +
              2 * allocation);
    bytes.string(set.name);
    bytes.string(set.name);
    files(set.fallback);
    bytes.add(sizeof(SniCertificateSpec), set.sni.capacity());
    bytes.add(sizeof(OpenSslCertificateSet::NamedContext), set.sni.size());
    for (const auto &sni : set.sni) {
      bytes.string(sni.name);
      bytes.string(sni.name);
      files(sni.files);
    }
  }
  return bytes.bytes();
}

std::shared_ptr<const ConfigSnapshot> ConfigGenerations::Record::lend_snapshot(
    std::shared_ptr<const ConfigSnapshot> backing) {
  return lend(std::move(backing), snapshot);
}

void ConfigGenerations::Record::pin_certificates() {
  if (certificates) {
    sets.reserve(certificates->sets.size());
    for (const auto &[name, set] : certificates->sets) {
      sets.push_back(set);
    }
  }
}

bool ConfigGenerations::admit(uint64_t bytes) noexcept {
  if (retained_ < kCapacity && bytes <= kByteCapacity - bytes_) {
    return true;
  }
  ++rejected_;
  return false;
}

void ConfigGenerations::stage(Record record) noexcept {
  auto free = std::ranges::find(records_, uint64_t{0}, &Record::generation);
  assert(free != records_.end());
  ++retained_;
  bytes_ += record.reserved_bytes;
  *free = std::move(record);
}

void ConfigGenerations::publish(const ConfigSnapshot &snapshot) noexcept {
  const auto record =
      std::ranges::find_if(records_, [&snapshot](const auto &entry) {
        return entry.snapshot && entry.snapshot->get() == &snapshot;
      });
  assert(record != records_.end());
  published_ = &*record;
}

void ConfigGenerations::collect() noexcept {
  for (auto &record : records_) {
    if (record.generation == 0 || is_active(record)) {
      continue;
    }
    const auto drop = [](auto &owner) {
      if (owner.use_count() == 1) {
        owner.reset();
      }
    };
    drop(record.snapshot);
    drop(record.roots);
    drop(record.certificates);
    // The private loans can only lose ownership after their public strong
    // count reaches zero. Roots and certificates are internal to delivery
    // and workers, where only existing strong owners can copy them.
    const auto only_anchor = [](const auto &owner) {
      return owner.use_count() == 1;
    };
    if (!record.snapshot) {
      std::erase_if(record.routes, only_anchor);
    }
    if (!record.certificates) {
      std::erase_if(record.sets, only_anchor);
    }
    if (!record.snapshot && !record.roots && !record.certificates &&
        record.routes.empty() && record.sets.empty()) {
      bytes_ -= record.reserved_bytes;
      record = {};
      --retained_;
      ++released_;
    }
  }
}

void ConfigGenerations::clear() noexcept {
  published_ = nullptr;
  collect();
  // After join only independently valid administrative loans can survive.
  // Their storage follows its last borrower once runtime accounting ends.
  records_ = {};
  retained_ = 0;
  bytes_ = 0;
}

} // namespace Coring5
