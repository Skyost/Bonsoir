#pragma once

#include "bonsoir_broadcast.h"

#include "generated.h"
#include "utilities.h"

using namespace flutter;

namespace bonsoir_windows {
  BonsoirBroadcast::BonsoirBroadcast(
    int _id,
    bool _printLogs,
    BinaryMessenger *_binaryMessenger,
    std::unique_ptr<BonsoirService> _servicePtr
  )
    : BonsoirAction("broadcast", Generated::broadcastMessages, _id, _printLogs, _binaryMessenger),
      servicePtr(std::move(_servicePtr)) {}

  BonsoirBroadcast::~BonsoirBroadcast() {
    dispose();
  }

  void BonsoirBroadcast::start() {
    // A second registration would replace the first's id and handle, leaving it listed and running after stop().
    if (isRunning()) {
      return;
    }
    std::vector<PCWSTR> propertyKeys;
    std::vector<PCWSTR> propertyValues;
    for (const auto &[key, value] : servicePtr->attributes) {
      PCWSTR duplicatedKey = _wcsdup(toUtf16(key).c_str());
      PCWSTR duplicatedValue = _wcsdup(toUtf16(value).c_str());
      if (duplicatedKey != nullptr && duplicatedValue != nullptr) {
        propertyKeys.push_back(duplicatedKey);
        propertyValues.push_back(duplicatedValue);
      }
    }
    propertyKeys.push_back(nullptr);
    propertyValues.push_back(nullptr);

    std::wstring host = !servicePtr->hostAddresses.empty() ? toUtf16(servicePtr->hostAddresses.front()) : (servicePtr->hostname.has_value() ? toUtf16(servicePtr->hostname.value()) : (getComputerName() + L".local"));
    PDNS_SERVICE_INSTANCE serviceInstance = DnsServiceConstructInstance(
      toUtf16(servicePtr->name + "." + servicePtr->type + ".local").c_str(),
      host.c_str(),
      nullptr,
      nullptr,
      static_cast<WORD>(servicePtr->port),
      0,
      0,
      static_cast<DWORD>(propertyKeys.size() - 1),
      propertyKeys.data(),
      propertyValues.data()
    );
    registerRequest.Version = DNS_QUERY_REQUEST_VERSION1;
    registerRequest.InterfaceIndex = 0;
    registerRequest.pServiceInstance = serviceInstance;
    registerRequest.pRegisterCompletionCallback = registerCallback;
    registerEnded.store(false);
    // Before the call: a callback may rename the service before it has returned.
    std::string description = servicePtr->getDescription();
    callbackId = listForCallbacks(this);
    registerRequest.pQueryContext = reinterpret_cast<PVOID>(callbackId);
    registerRequest.unicastEnabled = false;

    auto status = DnsServiceRegister(&registerRequest, &cancelHandle);
    if (status == DNS_REQUEST_PENDING) {
      BonsoirAction::start();
      log(logMessages.find(Generated::broadcastInitialized)->second, std::list<std::string>{description});
    } else {
      unlistForCallbacks(callbackId);
      onError(EncodableValue(std::to_string(status)), std::list<std::string>{description, std::to_string(status)});
      dispose();
    }
  }

  void BonsoirBroadcast::stop() {
    if (!isRunning()) {
      return;
    }
    BonsoirAction::stop();
    // First: the deregistration and the cancel call back too, and may do so after the broadcast is gone.
    // Once this returns no callback is running, so servicePtr is ours alone.
    unlistForCallbacks(callbackId);
    onSuccess(Generated::broadcastStopped, servicePtr);
    // A failed registration is over: the docs do not say it may be deregistered or cancelled.
    if (!registerEnded.load()) {
      DnsServiceDeRegister(&registerRequest, nullptr);
      DnsServiceRegisterCancel(&cancelHandle);
    }
  }

  void BonsoirBroadcast::dispose() {
    stop();
    BonsoirAction::dispose();
  }

  namespace {
    void handleRegisterResult(BonsoirBroadcast *broadcast, uintptr_t registrationId, DWORD status, PDNS_SERVICE_INSTANCE instance) {
      // No isRunning() check: this may come before DnsServiceRegister has returned, and being listed already
      // means the broadcast is alive and not stopped.
      // Two callbacks may run at once: the rename and its events in one step.
      const std::lock_guard<std::mutex> lock(broadcast->serviceMutex);
      if (status != ERROR_SUCCESS) {
        // Before looking at the instance: a failure may come without one.
        broadcast->registerEnded.store(true);
        broadcast->onError(EncodableValue(std::to_string(status)), std::list<std::string>{broadcast->servicePtr->getDescription(), std::to_string(status)});
        // Not here: stop() waits for running callbacks, this one among them, and disposing is the platform thread's.
        broadcast->stopOnPlatformThread(registrationId);
        return;
      }
      if (instance == nullptr || instance->pszInstanceName == nullptr) {
        return;
      }
      std::string name = std::get<0>(parseBonjourFqdn(toUtf8(instance->pszInstanceName)));
      if (name == "") {
        return;
      }
      std::shared_ptr<BonsoirService> servicePtr = broadcast->servicePtr;
      if (servicePtr->name != name) {
        // A copy: the service may be in a queued event being serialized on the platform thread (#159).
        std::string oldName = servicePtr->name;
        servicePtr = std::make_shared<BonsoirService>(*servicePtr);
        servicePtr->name = name;
        broadcast->servicePtr = servicePtr;
        broadcast->onSuccess(Generated::broadcastNameAlreadyExists, servicePtr, std::list<std::string>{oldName});
      }
      broadcast->onSuccess(Generated::broadcastStarted, servicePtr);
    }
  }

  void registerCallback(DWORD status, PVOID context, PDNS_SERVICE_INSTANCE instance) {
    uintptr_t registrationId = reinterpret_cast<uintptr_t>(context);
    withListedAction(registrationId, [&](BonsoirAction *action) {
      handleRegisterResult(static_cast<BonsoirBroadcast *>(action), registrationId, status, instance);
    });
    // "If not nullptr, then you are responsible for freeing the data using DnsServiceFreeInstance."
    if (instance) {
      DnsServiceFreeInstance(instance);
    }
  }
}  // namespace bonsoir_windows
