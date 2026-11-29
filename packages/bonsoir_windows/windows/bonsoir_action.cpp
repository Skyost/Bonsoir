#pragma once

#include "bonsoir_action.h"

#include <flutter/binary_messenger.h>
#include <flutter/event_stream_handler_functions.h>
#include <flutter/standard_method_codec.h>

#include <condition_variable>

using namespace flutter;

namespace bonsoir_windows {
  namespace {
    constexpr wchar_t kMessageWindowClassName[] = L"BonsoirWindowsEventMessageWindow";
    std::once_flag gRegisterMessageWindowClassFlag;

    struct ListedAction {
      BonsoirAction *action;
      int callbacksRunning = 0;
    };

    std::map<uintptr_t, std::shared_ptr<ListedAction>> gListedActions;
    std::mutex gListedActionsMutex;
    // Notified when a callback leaves, for unlistForCallbacks() waiting on the ones already inside.
    std::condition_variable gCallbackLeft;
    uintptr_t gLastCallbackId = 0;
  }

  uintptr_t listForCallbacks(BonsoirAction *action) {
    const std::lock_guard<std::mutex> lock(gListedActionsMutex);
    uintptr_t callbackId = ++gLastCallbackId;
    gListedActions[callbackId] = std::make_shared<ListedAction>(ListedAction{action});
    return callbackId;
  }

  void unlistForCallbacks(uintptr_t callbackId) {
    std::unique_lock<std::mutex> lock(gListedActionsMutex);
    auto iterator = gListedActions.find(callbackId);
    if (iterator == gListedActions.end()) {
      return;
    }
    std::shared_ptr<ListedAction> listed = iterator->second;
    gListedActions.erase(iterator);
    gCallbackLeft.wait(lock, [&listed] { return listed->callbacksRunning == 0; });
  }

  bool withListedAction(uintptr_t callbackId, const std::function<void(BonsoirAction *)> &body) {
    std::shared_ptr<ListedAction> listed;
    {
      const std::lock_guard<std::mutex> lock(gListedActionsMutex);
      auto iterator = gListedActions.find(callbackId);
      if (iterator == gListedActions.end()) {
        return false;
      }
      listed = iterator->second;
      listed->callbacksRunning++;
    }
    // Left even if body throws: unlistForCallbacks() would otherwise wait forever.
    struct Leave {
      ListedAction *listed;
      ~Leave() {
        {
          const std::lock_guard<std::mutex> lock(gListedActionsMutex);
          listed->callbacksRunning--;
        }
        gCallbackLeft.notify_all();
      }
    } leave{listed.get()};
    body(listed->action);
    return true;
  }

  BonsoirAction::BonsoirAction(
    std::string _action,
    const std::map<std::string, std::string> _logMessages,
    int _id,
    bool _printLogs,
    BinaryMessenger *_binaryMessenger
  )
    : action(_action),
      logMessages(_logMessages),
      id(_id),
      eventChannel(std::make_unique<EventChannel<EncodableValue>>(_binaryMessenger, "fr.skyost.bonsoir." + _action + "." + std::to_string(id), &StandardMethodCodec::GetInstance())),
      printLogs(_printLogs) {
    RegisterMessageWindowClass();
    messageWindow = CreateWindowExW(
      0,
      kMessageWindowClassName,
      L"",
      0,
      0,
      0,
      0,
      0,
      HWND_MESSAGE,
      nullptr,
      GetModuleHandle(nullptr),
      this
    );

    eventChannel->SetStreamHandler(
      std::make_unique<StreamHandlerFunctions<EncodableValue>>(
        [this](const EncodableValue *arguments, std::unique_ptr<EventSink<EncodableValue>> &&events)
          -> std::unique_ptr<StreamHandlerError<EncodableValue>> {
          eventSink = std::move(events);
          processEventQueue();
          return nullptr;
        },
        [this](const EncodableValue *arguments)
          -> std::unique_ptr<StreamHandlerError<EncodableValue>> {
          eventSink = nullptr;
          if (shouldDisposeAfterStreamCancel && messageWindow) {
            PostMessage(messageWindow, disposeAfterStreamCancelMessage, 0, 0);
          }
          return nullptr;
        }
      )
    );
  }

  void BonsoirAction::start() {
    state.store(1, std::memory_order_release);
  }

  bool BonsoirAction::isRunning() {
    return state.load(std::memory_order_acquire) == 1;
  }

  void BonsoirAction::stop() {
    state.store(0, std::memory_order_release);
  }

  void BonsoirAction::dispose() {
    stop();
    shouldDisposeAfterStreamCancel = false;
    disposeAfterStreamCancelCallback = nullptr;
    if (messageWindow) {
      DestroyWindow(messageWindow);
      messageWindow = nullptr;
    }
    if (eventChannel) {
      // Unregistering reaches FlutterDesktopMessengerSetCallback, which dereferences the engine.
      if (!engineGone) {
        eventChannel->SetStreamHandler(nullptr);
      }
      eventChannel = nullptr;
    }
  }

  void BonsoirAction::detachFromEngine() {
    engineGone = true;
    eventSink = nullptr;
  }

  void BonsoirAction::disposeAfterStreamCancel(std::function<void(int)> callback) {
    shouldDisposeAfterStreamCancel = true;
    disposeAfterStreamCancelCallback = callback;
    if (!eventSink && messageWindow) {
      PostMessage(messageWindow, disposeAfterStreamCancelMessage, 0, 0);
    }
  }

  void BonsoirAction::stopOnPlatformThread(uintptr_t forCallbackId) {
    // Dropped with the window when the action is disposed first.
    if (messageWindow) {
      PostMessage(messageWindow, stopMessage, static_cast<WPARAM>(forCallbackId), 0);
    }
  }

  void BonsoirAction::postPlatformTasks() {
    if (messageWindow) {
      PostMessage(messageWindow, platformTasksMessage, 0, 0);
    }
  }

  void BonsoirAction::onEvent(std::shared_ptr<EventObject> eventObjectPtr, std::list<std::string> parameters) {
    log(eventObjectPtr->message, parameters);
    {
      std::scoped_lock lock{mutex};
      eventQueue.push(std::move(eventObjectPtr));
    }
    if (messageWindow) {
      PostMessage(messageWindow, processEventQueueMessage, 0, 0);
    }
  }

  void BonsoirAction::log(std::string message, std::list<std::string> parameters) {
    if (printLogs) {
      std::cout << ("[" + action + "] [" + std::to_string(id) + "] " + format(message, parameters)) << std::endl;
    }
  }

  std::string BonsoirAction::format(std::string message, std::list<std::string> parameters) {
    std::string result = message;
    for (auto const &parameter : parameters) {
      size_t position = result.find("%s");
      if (position != std::string::npos) {
        result.replace(position, 2, parameter);
      }
    }
    return result;
  }

  void BonsoirAction::processEventQueue() {
    if (!eventSink) {
      return;
    }
    std::scoped_lock lock{mutex};
    while (!eventQueue.empty()) {
      eventQueue.front()->process(this);
      eventQueue.pop();
    }
  }

  void BonsoirAction::RegisterMessageWindowClass() {
    std::call_once(gRegisterMessageWindowClassFlag, []() {
      WNDCLASSW windowClass{};
      windowClass.lpfnWndProc = BonsoirAction::MessageWindowProc;
      windowClass.hInstance = GetModuleHandle(nullptr);
      windowClass.lpszClassName = kMessageWindowClassName;
      RegisterClassW(&windowClass);
    });
  }

  LRESULT CALLBACK BonsoirAction::MessageWindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_NCCREATE) {
      const auto createStruct = reinterpret_cast<CREATESTRUCT*>(lparam);
      SetWindowLongPtr(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(createStruct->lpCreateParams));
      return TRUE;
    }

    auto action = reinterpret_cast<BonsoirAction*>(GetWindowLongPtr(hwnd, GWLP_USERDATA));
    if (message == processEventQueueMessage && action) {
      action->processEventQueue();
      return 0;
    }
    if (message == platformTasksMessage && action) {
      action->runPlatformTasks();
      return 0;
    }
    if (message == stopMessage && action) {
      if (static_cast<uintptr_t>(wparam) == action->callbackId) {
        action->stop();
      }
      return 0;
    }
    if (message == disposeAfterStreamCancelMessage && action) {
      auto callback = action->disposeAfterStreamCancelCallback;
      if (callback) {
        callback(action->id);
      }
      return 0;
    }

    return DefWindowProc(hwnd, message, wparam, lparam);
  }

  EventObject::EventObject(std::string _message)
    : message(_message) {}

  SuccessObject::SuccessObject(std::string _id, std::string _message, std::shared_ptr<BonsoirService> _service)
    : EventObject(_message), id(_id), service(_service) {}

  void SuccessObject::process(BonsoirAction *action) {
    action->eventSink->Success(toEncodable());
  }

  EncodableMap SuccessObject::toEncodable() const {
    auto result = EncodableMap{{EncodableValue("id"), EncodableValue(id)}};
    if (service) {
      result.insert({EncodableValue("service"), service->toEncodable()});
    }
    return result;
  }

  ErrorObject::ErrorObject(std::string _message, EncodableValue _details)
    : EventObject(_message), details(_details) {}

  void ErrorObject::process(BonsoirAction *action) {
    action->eventSink->Error(action->action + "Error", message, details);
  }
}  // namespace bonsoir_windows
