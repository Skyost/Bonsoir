#pragma once

#include "bonsoir_discovery.h"

#include "generated.h"
#include "utilities.h"

#include <algorithm>
#include <optional>
#include <ws2tcpip.h>

using namespace flutter;

namespace bonsoir_windows {
  namespace {
    // One DnsServiceResolve call. Windows calls back once per result until it is cancelled, so it stays
    // listed until stop(), a new resolve of the same service, or the service being lost takes it out.
    struct ResolveRequest {
      uintptr_t id;
      BonsoirDiscovery *discovery;
      std::string serviceName;
      std::string serviceType;
      DNS_SERVICE_CANCEL cancelHandle{};
      bool answered = false;  // A result has been reported: later ones only refresh the service.
      // A failure ended it. Never cancelled then: the docs do not say a finished query may be.
      bool finished = false;
    };

    // Keyed by the id given to the callback as its context: one that comes after the request is taken out finds nothing.
    std::map<uintptr_t, std::unique_ptr<ResolveRequest>> gPendingResolves;
    // Taken out on a DNS thread (the service was lost), waiting for the platform thread to cancel them.
    std::vector<std::unique_ptr<ResolveRequest>> gResolvesToCancel;
    // Guards both. Held by a resolve callback to its end; never held across a cancel, which waits for running callbacks.
    std::mutex gPendingResolvesMutex;
    uintptr_t gLastResolveId = 0;

    using ResolveRequests = std::vector<std::unique_ptr<ResolveRequest>>;

    // Takes the discovery's requests out (only those of one service, if a name is given). Caller holds gPendingResolvesMutex.
    void takeResolves(ResolveRequests &into, BonsoirDiscovery *discovery, const std::string *serviceName = nullptr, const std::string *serviceType = nullptr) {
      for (auto iterator = gPendingResolves.begin(); iterator != gPendingResolves.end();) {
        ResolveRequest *request = iterator->second.get();
        if (request->discovery == discovery && (serviceName == nullptr || (request->serviceName == *serviceName && request->serviceType == *serviceType))) {
          into.push_back(std::move(iterator->second));
          iterator = gPendingResolves.erase(iterator);
        } else {
          ++iterator;
        }
      }
    }

    // Takes the discovery's requests waiting for a cancel out. Caller holds gPendingResolvesMutex.
    void takeResolvesToCancel(ResolveRequests &into, BonsoirDiscovery *discovery) {
      for (auto iterator = gResolvesToCancel.begin(); iterator != gResolvesToCancel.end();) {
        if ((*iterator)->discovery == discovery) {
          into.push_back(std::move(*iterator));
          iterator = gResolvesToCancel.erase(iterator);
        } else {
          ++iterator;
        }
      }
    }

    // Platform thread, holding no lock: DnsServiceResolveCancel waits for a running callback, which takes gPendingResolvesMutex.
    // A request taken out is no longer written by a callback, so finished is read here safely.
    void cancelResolves(ResolveRequests &requests) {
      for (auto &request : requests) {
        if (!request->finished) {
          DnsServiceResolveCancel(&request->cancelHandle);
        }
      }
    }

    std::list<std::shared_ptr<BonsoirService>>::iterator findListed(std::list<std::shared_ptr<BonsoirService>> &services, const std::string &serviceName, const std::string &serviceType) {
      return std::find_if(services.begin(), services.end(), [&](const std::shared_ptr<BonsoirService> &service) {
        return service->name == serviceName && service->type == serviceType;
      });
    }

    std::vector<std::string> serviceInstanceIpAddresses(PDNS_SERVICE_INSTANCE serviceInstance) {
      std::vector<std::string> hostAddresses;
      char buffer[INET6_ADDRSTRLEN] = {};

      if (serviceInstance->ip4Address != nullptr) {
        IN_ADDR address{};
        address.S_un.S_addr = *serviceInstance->ip4Address;
        if (InetNtopA(AF_INET, &address, buffer, INET_ADDRSTRLEN) != nullptr) {
          hostAddresses.push_back(std::string(buffer));
        }
      }

      if (serviceInstance->ip6Address != nullptr) {
        if (InetNtopA(AF_INET6, serviceInstance->ip6Address, buffer, INET6_ADDRSTRLEN) != nullptr) {
          hostAddresses.push_back(std::string(buffer));
        }
      }

      return hostAddresses;
    }
  }

  BonsoirDiscovery::BonsoirDiscovery(
    int _id,
    bool _printLogs,
    BinaryMessenger *_binaryMessenger,
    std::string _type
  )
    : BonsoirAction("discovery", Generated::discoveryMessages, _id, _printLogs, _binaryMessenger),
      type(_type) {}

  BonsoirDiscovery::~BonsoirDiscovery() {
    dispose();
  }

  void BonsoirDiscovery::start() {
    // A second browse would replace the first's id and handle, leaving it listed and running after stop().
    if (isRunning()) {
      return;
    }
    browseEnded.store(false);
    callbackId = listForCallbacks(this);
    auto queryName = toUtf16(type + ".local");
    DNS_SERVICE_BROWSE_REQUEST browseRequest{};
    browseRequest.Version = DNS_QUERY_REQUEST_VERSION1;
    browseRequest.InterfaceIndex = 0;
    browseRequest.QueryName = queryName.c_str();
    browseRequest.pBrowseCallback = browseCallback;
    browseRequest.pQueryContext = reinterpret_cast<PVOID>(callbackId);
    DNS_STATUS status = DnsServiceBrowse(&browseRequest, &cancelHandle);
    if (status == DNS_REQUEST_PENDING) {
      BonsoirAction::start();
      onSuccess(Generated::discoveryStarted, nullptr, std::list<std::string>{type});
    } else {
      unlistForCallbacks(callbackId);
      onError(EncodableValue(std::to_string(status)), std::list<std::string>{std::to_string(status)});
      dispose();
    }
  }

  void BonsoirDiscovery::stop() {
    if (!isRunning()) {
      return;
    }
    BonsoirAction::stop();
    // Before the cancel, so that the callback it causes finds nothing; and no browse callback is left running
    // once this returns, so nothing can be listed or sent after the stopped event, and the discovery may be destroyed.
    unlistForCallbacks(callbackId);
    ResolveRequests requests;
    {
      const std::lock_guard<std::mutex> lock(gPendingResolvesMutex);
      takeResolves(requests, this);
      takeResolvesToCancel(requests, this);
    }
    cancelResolves(requests);
    {
      const std::lock_guard<std::mutex> lock(servicesMutex);
      services.clear();
    }
    onSuccess(Generated::discoveryStopped, nullptr, std::list<std::string>{type});
    // One cancelled by someone else is over already.
    if (!browseEnded.load()) {
      DnsServiceBrowseCancel(&cancelHandle);
    }
  }

  void BonsoirDiscovery::runPlatformTasks() {
    ResolveRequests requests;
    {
      const std::lock_guard<std::mutex> lock(gPendingResolvesMutex);
      takeResolvesToCancel(requests, this);
    }
    cancelResolves(requests);
  }

  std::shared_ptr<BonsoirService> BonsoirDiscovery::findService(std::string serviceName, std::string serviceType) {
    const std::lock_guard<std::mutex> lock(servicesMutex);
    auto iterator = findListed(services, serviceName, serviceType);
    return iterator == services.end() ? nullptr : *iterator;
  }

  void BonsoirDiscovery::onServiceFound(std::shared_ptr<BonsoirService> service) {
    const std::lock_guard<std::mutex> lock(servicesMutex);
    auto iterator = findListed(services, service->name, service->type);
    if (iterator == services.end()) {
      services.push_back(service);
      onSuccess(Generated::discoveryServiceFound, service);
      return;
    }
    // A browse result carries no address: keep what a resolve found.
    const std::shared_ptr<BonsoirService> &listed = *iterator;
    if (service->hostAddresses.empty() && !listed->hostAddresses.empty()) {
      service->hostAddresses = listed->hostAddresses;
    }
    if (!service->hostname && listed->hostname) {
      service->hostname = listed->hostname;
    }
    if (service->port == 0 && listed->port != 0) {
      service->port = listed->port;
    }
    *iterator = service;
    onSuccess(Generated::discoveryServiceUpdated, service);
  }

  void BonsoirDiscovery::onServiceLost(std::string serviceName, std::string serviceType) {
    bool any;
    {
      // Both locks, in the resolve callback's order: the service and its resolves go in one step, so no resolve
      // answers for a service gone, and none started after it is found again is taken for one of its old ones.
      const std::lock_guard<std::mutex> resolvesLock(gPendingResolvesMutex);
      const std::lock_guard<std::mutex> servicesLock(servicesMutex);
      auto iterator = findListed(services, serviceName, serviceType);
      if (iterator == services.end()) {
        return;
      }
      onSuccess(Generated::discoveryServiceLost, *iterator);
      services.erase(iterator);
      // They would only answer for a service no longer listed; cancelled on the platform thread.
      ResolveRequests requests;
      takeResolves(requests, this, &serviceName, &serviceType);
      any = !requests.empty();
      for (auto &request : requests) {
        gResolvesToCancel.push_back(std::move(request));
      }
    }
    if (any) {
      postPlatformTasks();
    }
  }

  void BonsoirDiscovery::onServiceResolved(std::string serviceName, std::string serviceType, PDNS_SERVICE_INSTANCE serviceInstance, bool firstResult) {
    const std::lock_guard<std::mutex> lock(servicesMutex);
    auto iterator = findListed(services, serviceName, serviceType);
    if (iterator == services.end()) {
      // resolveService() found it listed, and stop() takes the request out first: it was lost meanwhile,
      // and the user has had discoveryServiceLost for it.
      return;
    }
    if (serviceInstance) {
      // A copy: the listed service may be in a queued event being serialized on the platform thread (#159).
      auto resolvedPtr = std::make_shared<BonsoirService>(**iterator);
      std::vector<std::string> hostAddresses = serviceInstanceIpAddresses(serviceInstance);
      if (!firstResult) {
        // A later result may carry only the other address family: keep what the ones before it found.
        for (const std::string &address : resolvedPtr->hostAddresses) {
          if (std::find(hostAddresses.begin(), hostAddresses.end(), address) == hostAddresses.end()) {
            hostAddresses.push_back(address);
          }
        }
      }
      resolvedPtr->hostAddresses = hostAddresses;
      if (serviceInstance->pszHostName != nullptr) {
        resolvedPtr->hostname = toUtf8(serviceInstance->pszHostName);
      }
      // A later result may be partial: it changes only what it carries.
      if (firstResult || serviceInstance->wPort != 0) {
        resolvedPtr->port = serviceInstance->wPort;
      }
      if (firstResult || serviceInstance->dwPropertyCount > 0) {
        resolvedPtr->attributes.clear();
      }
      if (serviceInstance->dwPropertyCount > 0 && serviceInstance->keys != nullptr) {
        for (DWORD i = 0; i < serviceInstance->dwPropertyCount; i++) {
          if (serviceInstance->keys[i] != nullptr) {
            std::string key = toUtf8(serviceInstance->keys[i]);
            std::string value = "";
            if (serviceInstance->values != nullptr && serviceInstance->values[i] != nullptr) {
              value = toUtf8(serviceInstance->values[i]);
            }
            resolvedPtr->attributes[key] = value;
          }
        }
      }
      *iterator = resolvedPtr;
    }
    onSuccess(Generated::discoveryServiceResolved, *iterator);
  }

  void BonsoirDiscovery::onServiceResolveFailed(std::string serviceName, std::string serviceType, DWORD status) {
    const std::lock_guard<std::mutex> lock(servicesMutex);
    auto iterator = findListed(services, serviceName, serviceType);
    if (iterator != services.end()) {
      onSuccess(Generated::discoveryServiceResolveFailed, *iterator, std::list<std::string>{std::to_string(status)});
    }
    // Otherwise it was lost since resolveService() found it listed, and the user has had discoveryServiceLost.
  }

  void BonsoirDiscovery::resolveService(std::string serviceName, std::string serviceType) {
    std::shared_ptr<BonsoirService> servicePtr;
    ResolveRequests previous;
    ResolveRequest *request = nullptr;
    uintptr_t requestId = 0;
    {
      // Both locks, in onServiceLost's order: a request is only listed for a service listed at that moment,
      // so losing the service always takes its request out.
      const std::lock_guard<std::mutex> resolvesLock(gPendingResolvesMutex);
      const std::lock_guard<std::mutex> servicesLock(servicesMutex);
      auto iterator = findListed(services, serviceName, serviceType);
      if (iterator != services.end()) {
        servicePtr = *iterator;
        // A new resolve of the service replaces the one before it, which would otherwise run until stop().
        takeResolves(previous, this, &serviceName, &serviceType);
        requestId = ++gLastResolveId;
        request = new ResolveRequest{requestId, this, serviceName, serviceType};
        gPendingResolves[requestId].reset(request);
      }
    }
    if (servicePtr == nullptr) {
      onError(nullptr, std::list<std::string>{serviceName, serviceType}, logMessages.find(Generated::discoveryUndiscoveredServiceResolveFailed)->second);
      return;
    }
    cancelResolves(previous);
    auto queryName = toUtf16(servicePtr->name + "." + servicePtr->type + ".local");
    DNS_SERVICE_RESOLVE_REQUEST resolveRequest{};
    resolveRequest.Version = DNS_QUERY_REQUEST_VERSION1;
    resolveRequest.InterfaceIndex = 0;
    resolveRequest.QueryName = const_cast<PWSTR>(queryName.c_str());
    resolveRequest.pResolveCompletionCallback = resolveCallback;
    resolveRequest.pQueryContext = reinterpret_cast<PVOID>(requestId);
    // Listed before the call, which may call back before it returns. A DNS thread may move it to gResolvesToCancel
    // meanwhile (the service lost), but only the platform thread frees requests, so it is still alive afterwards.
    DNS_STATUS status = DnsServiceResolve(&resolveRequest, &request->cancelHandle);
    if (status != DNS_REQUEST_PENDING) {
      std::unique_ptr<ResolveRequest> failed;
      {
        const std::lock_guard<std::mutex> lock(gPendingResolvesMutex);
        auto iterator = gPendingResolves.find(requestId);
        if (iterator != gPendingResolves.end()) {
          failed = std::move(iterator->second);
          gPendingResolves.erase(iterator);
        } else {
          auto waiting = std::find_if(gResolvesToCancel.begin(), gResolvesToCancel.end(), [request](const std::unique_ptr<ResolveRequest> &r) { return r.get() == request; });
          if (waiting != gResolvesToCancel.end()) {
            failed = std::move(*waiting);
            gResolvesToCancel.erase(waiting);
          }
        }
      }
      onServiceResolveFailed(serviceName, serviceType, status);
    }
  }

  void BonsoirDiscovery::dispose() {
    stop();
    BonsoirAction::dispose();
  }

  namespace {
    void handleBrowseResult(BonsoirDiscovery *discovery, uintptr_t browseId, DWORD status, PDNS_RECORD dnsRecord) {
      if (status != ERROR_SUCCESS) {
        // Ended: ERROR_CANCELLED is not stop()'s own cancel, which unlists the browse first, so someone else's;
        // any other status is an error. Like a failed resolve, not cancelled afterwards.
        discovery->browseEnded.store(true);
        if (status != ERROR_CANCELLED) {
          discovery->onError(EncodableValue(std::to_string(status)), std::list<std::string>{std::to_string(status)});
        }
        // Not here: stop() waits for running browse callbacks, this one among them.
        discovery->stopOnPlatformThread(browseId);
        return;
      }

      if (dnsRecord == nullptr) {
        return;
      }

      auto serviceData = parseBonjourFqdn(toUtf8(dnsRecord->Data.PTR.pNameHost));
      std::string name = std::get<0>(serviceData);
      std::string type = std::get<1>(serviceData);

      if (dnsRecord->dwTtl == 0) {
        discovery->onServiceLost(name, type);
        return;
      }
      std::shared_ptr<BonsoirService> newServicePtr = std::make_shared<BonsoirService>(
        name,
        type,
        0,
        std::vector<std::string>(),
        std::nullopt,
        std::map<std::string, std::string>()
      );
      PDNS_RECORD txtRecord = dnsRecord;
      while (txtRecord != nullptr) {
        if (txtRecord->wType == DNS_TYPE_TEXT) {
          DNS_TXT_DATAW *pData = &txtRecord->Data.TXT;
          for (DWORD s = 0; s < pData->dwStringCount; s++) {
            std::string record = toUtf8(std::wstring(pData->pStringArray[s]));
            std::string key = record;
            std::string value = "";
            int splitIndex = static_cast<int>(record.find("="));
            if (splitIndex != std::string::npos) {
              key = record.substr(0, splitIndex);
              value = record.substr(splitIndex + 1, record.length());
            }
            if (key.rfind("=", 0) == std::string::npos && newServicePtr->attributes.find(key) == newServicePtr->attributes.end()) {
              newServicePtr->attributes.insert({key, value});
            }
          }
        }
        txtRecord = txtRecord->pNext;
      }
      discovery->onServiceFound(newServicePtr);
    }
  }

  void browseCallback(DWORD status, PVOID context, PDNS_RECORD dnsRecord) {
    uintptr_t browseId = reinterpret_cast<uintptr_t>(context);
    withListedAction(browseId, [&](BonsoirAction *action) {
      handleBrowseResult(static_cast<BonsoirDiscovery *>(action), browseId, status, dnsRecord);
    });
    if (dnsRecord) {
      DnsRecordListFree(dnsRecord, DnsFreeRecordList);
    }
  }

  void resolveCallback(DWORD status, PVOID context, PDNS_SERVICE_INSTANCE serviceInstance) {
    {
      // Held to the end: stop() takes the request out under it before the discovery can be destroyed.
      const std::lock_guard<std::mutex> lock(gPendingResolvesMutex);
      uintptr_t requestId = reinterpret_cast<uintptr_t>(context);
      auto iterator = gPendingResolves.find(requestId);
      if (iterator == gPendingResolves.end()) {
        // Its service lost, waiting for the platform thread to cancel it: nothing to report, but a failure
        // still ends it, and a finished query is not cancelled.
        auto waiting = std::find_if(gResolvesToCancel.begin(), gResolvesToCancel.end(), [requestId](const std::unique_ptr<ResolveRequest> &request) { return request->id == requestId; });
        if (waiting != gResolvesToCancel.end() && status != ERROR_SUCCESS) {
          (*waiting)->finished = true;
        }
      } else {
        // Every result is handled, and the request stays listed for the next one. A failure ends the query;
        // only the first result reports one, as a later one would follow a result already given.
        ResolveRequest *request = iterator->second.get();
        BonsoirDiscovery *discovery = request->discovery;
        bool firstResult = !request->answered;
        request->answered = true;
        if (request->finished) {
          // Nothing comes after the end.
        } else if (status != ERROR_SUCCESS) {
          request->finished = true;
          if (firstResult) {
            discovery->onServiceResolveFailed(request->serviceName, request->serviceType, status);
          }
        } else {
          discovery->onServiceResolved(request->serviceName, request->serviceType, serviceInstance, firstResult);
        }
      }
    }
    if (serviceInstance) {
      DnsServiceFreeInstance(serviceInstance);
    }
  }
}  // namespace bonsoir_windows
