#pragma once
#include "HomeSpan.h"
#include "event_bus.hpp"

namespace Service
{
  struct LockManagement : SpanService
  {
    LockManagement();
  };
  struct NFCAccess : SpanService
  {
    NFCAccess();
  };
}

class GarageDoorManager;
class ConfigManager;
class ReaderDataManager;
namespace espConfig { struct misc_config_t; };

class HomeKitGarageDoor {
public:
    HomeKitGarageDoor(std::function<void(int)> &conn_cb, GarageDoorManager& garageDoorManager, ConfigManager& configManager, ReaderDataManager& readerDataManager);
    /**
 * @brief Unsubscribes HomeKitLock from its EventBus topics.
 *
 * Ensures the instance's subscriptions for garage door state changes and HomeKit events are removed from the global EventBus when the object is destroyed.
 */
~HomeKitGarageDoor() {EventBus::Bus::instance().unsubscribe(m_door_state_changed);EventBus::Bus::instance().unsubscribe(m_hk_event);}
    void begin();
    void updateDoorState(int currentState, int targetState);
    void updateBatteryStatus(uint8_t batteryLevel, bool isLow);

private:
    SpanCharacteristic* m_doorCurrentState;
    SpanCharacteristic* m_doorTargetState;
    SpanCharacteristic* m_statusLowBattery;
    SpanCharacteristic* m_batteryLevel;

    GarageDoorManager& m_garageDoorManager;
    ConfigManager& m_configManager;
    ReaderDataManager& m_readerDataManager;

    std::function<void(int)> &conn_cb;

    void initializeETH();
    static void ethEventHandler(arduino_event_id_t event, arduino_event_info_t info);

    static void connectionEstablished(int status);

    static void staticControllerCallback();
    void controllerCallback();
    void setupDebugCommands();

    static const char* TAG;
    const EventBus::TopicHandle bus_topic;
    EventBus::SubscriberHandle m_door_state_changed;
    EventBus::SubscriberHandle m_hk_event;

    struct NFCAIS : Service::AccessoryInformation {
      NFCAIS(const espConfig::misc_config_t& config);
    };
    struct LockManagementService : Service::LockManagement {
      LockManagementService();
    };
    struct GarageDoorOpenerService : Service::GarageDoorOpener {
      GarageDoorManager& m_garageDoorManager;
      SpanCharacteristic* m_doorTargetState;
      SpanCharacteristic* m_doorCurrentState;
      SpanCharacteristic* m_obstructionDetected;
      GarageDoorOpenerService(HomeKitGarageDoor& bridge, GarageDoorManager& garageDoorManager);
      boolean update() override;
    };
    struct NFCAccessService : Service::NFCAccess {
        ReaderDataManager& m_readerDataManager;
        SpanCharacteristic* m_nfcControlPoint;
        NFCAccessService(ReaderDataManager& readerDataManager);
        boolean update() override;
    };
    struct PhysicalLockBatteryService : Service::BatteryService {
        PhysicalLockBatteryService(HomeKitGarageDoor& bridge);
    };
};
