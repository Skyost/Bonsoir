#pragma once

#include "bonsoir_action.h"

using namespace flutter;

namespace bonsoir_windows {
  class BonsoirBroadcast : public BonsoirAction {
   public:
    // Replaced, never modified, by a register callback renaming it: read and replaced under serviceMutex.
    std::shared_ptr<BonsoirService> servicePtr;
    std::mutex serviceMutex;

    // The registration failed: stop() has nothing to deregister or cancel.
    std::atomic<bool> registerEnded = false;

    BonsoirBroadcast(
      int _id,
      bool _printLogs,
      flutter::BinaryMessenger *_binaryMessenger,
      std::unique_ptr<BonsoirService> _servicePtr
    );

    BonsoirBroadcast(BonsoirBroadcast const &) = delete;

    BonsoirBroadcast &operator=(const BonsoirBroadcast &) = delete;

    ~BonsoirBroadcast();

    void start() override;

    void stop() override;

    void dispose() override;

   private:
    DNS_SERVICE_REGISTER_REQUEST registerRequest{};
  };

  void registerCallback(DWORD status, PVOID context, PDNS_SERVICE_INSTANCE instance);
}  // namespace bonsoir_windows
