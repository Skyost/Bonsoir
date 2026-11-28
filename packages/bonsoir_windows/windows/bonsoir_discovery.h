#pragma once

#include "bonsoir_action.h"

namespace bonsoir_windows {
  class BonsoirDiscovery : public BonsoirAction {
   public:
    std::string type;
    // Services are never modified once listed: queued events serialize them on the platform thread.
    std::list<std::shared_ptr<BonsoirService>> services;
    std::mutex servicesMutex;

    BonsoirDiscovery(
      int _id,
      bool _printLogs,
      flutter::BinaryMessenger *_binaryMessenger,
      std::string type
    );

    ~BonsoirDiscovery();

    void start() override;

    // Platform thread only, as are start(), resolveService() and dispose(): DNS threads ask for it with stopOnPlatformThread().
    void stop() override;

    std::shared_ptr<BonsoirService> findService(std::string serviceName, std::string serviceType);

    // Each looks the service up by name and type, changes the list and sends its event under one lock,
    // so a callback on another thread cannot change the entry in between.
    void onServiceFound(std::shared_ptr<BonsoirService> service);

    void onServiceLost(std::string serviceName, std::string serviceType);

    // Nothing if the service was lost meanwhile.
    void onServiceResolved(std::string serviceName, std::string serviceType, PDNS_SERVICE_INSTANCE serviceInstance, bool firstResult);

    // Nothing if the service was lost meanwhile.
    void onServiceResolveFailed(std::string serviceName, std::string serviceType, DWORD status);

    // Cancels the resolves of services lost meanwhile.
    void runPlatformTasks() override;

    // The browse ended on its own (an error, or cancelled by someone else): stop() does not cancel it.
    std::atomic<bool> browseEnded = false;

    void resolveService(std::string serviceName, std::string serviceType);

    void dispose() override;

  };

  void browseCallback(DWORD status, PVOID context, PDNS_RECORD dnsRecord);

  void resolveCallback(DWORD status, PVOID context, PDNS_SERVICE_INSTANCE serviceInstance);
}  // namespace bonsoir_windows
