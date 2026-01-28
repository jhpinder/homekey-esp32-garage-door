#include "esp_log.h"
#include "esp_timer.h"
#include "config.hpp"
#include "GarageDoorManager.hpp"
#include "HardwareManager.hpp"
#include "eventStructs.hpp"
#include "driver/gpio.h"
#include <Arduino.h>

const char* GarageDoorManager::TAG = "GarageDoorManager";

static EventBus::Bus& event_bus = EventBus::Bus::instance();

/**
 * @brief Initialize a GarageDoorManager with configuration and wire its event handlers.
 *
 * Sets initial current and target states based on sensor reading, registers EventBus topics and
 * subscriptions for door state updates and NFC events, and creates timers for transition, jam detection,
 * and pulse control.
 *
 * @param miscConfig Configuration controlling NFC behavior and high-level flags.
 * @param actionsConfig Configuration defining action behaviors.
 */
GarageDoorManager::GarageDoorManager(const espConfig::misc_config_t& miscConfig, const espConfig::actions_config_t& actionsConfig)
    : m_miscConfig(miscConfig),
      m_actionsConfig(actionsConfig),
      m_currentState(DoorState::CLOSED),
      m_targetState(DoorState::CLOSED),
      bus_topic(event_bus.register_topic(DOOR_BUS_TOPIC))
{
  // Subscribe to override state events (external state sync)
  m_override_state_event = event_bus.subscribe(event_bus.register_topic(DOOR_O_STATE_CHANGED), [&](const EventBus::Event& event, void* context){
      if(event.payload_size == 0 || event.payload == nullptr) return;
      std::span<const uint8_t> payload(static_cast<const uint8_t*>(event.payload), event.payload_size);
      std::error_code ec;
      EventDoorState s = alpaca::deserialize<EventDoorState>(payload, ec);
      if(ec) { ESP_LOGE(TAG, "Failed to deserialize override state event: %s", ec.message().c_str()); return; }
      ESP_LOGD(TAG, "Received override state event: %d -> %d", s.currentState, s.targetState);
      overrideState(s.currentState, s.targetState);
    });
    
  // Subscribe to target state change events
  m_target_state_event = event_bus.subscribe(event_bus.register_topic(DOOR_T_STATE_CHANGED), [&](const EventBus::Event& event, void* context){
      if(event.payload_size == 0 || event.payload == nullptr) return;
      std::span<const uint8_t> payload(static_cast<const uint8_t*>(event.payload), event.payload_size);
      std::error_code ec;
      EventDoorState s = alpaca::deserialize<EventDoorState>(payload, ec);
      if(ec) { ESP_LOGE(TAG, "Failed to deserialize target state event: %s", ec.message().c_str()); return; }
      ESP_LOGD(TAG, "Received target state event: %d -> %d", s.currentState, s.targetState);
      setTargetState(s.targetState, Source(s.source));
    });
    
  // Subscribe to update state events (sensor-based updates)
  m_update_state_event = event_bus.subscribe(event_bus.register_topic(DOOR_UPDATE_BUS_TOPIC), [&](const EventBus::Event& event, void* context){
      if(event.payload_size == 0 || event.payload == nullptr) return;
      std::span<const uint8_t> payload(static_cast<const uint8_t*>(event.payload), event.payload_size);
      std::error_code ec;
      EventDoorState s = alpaca::deserialize<EventDoorState>(payload, ec);
      if(ec) { ESP_LOGE(TAG, "Failed to deserialize update state event: %s", ec.message().c_str()); return; }
      ESP_LOGD(TAG, "Received update state event: %d -> %d", s.currentState, s.targetState);
      m_currentState = s.currentState;
      s.targetState = m_targetState;
      s.source = GarageDoorManager::INTERNAL;
      std::vector<uint8_t> d;
      alpaca::serialize(s, d);
      event_bus.publish({bus_topic, 0, d.data(), d.size()});
    });

  // Create transition timer (fires after expected transition time to check state)
  esp_timer_create_args_t transitionTimer_arg = {
    .callback = handleTransitionTimer,
    .arg = this,
    .name = "doorTransitionTimer"
  };
  esp_timer_create(&transitionTimer_arg, &m_transitionTimer);

  // Create jam timer (fires if door hasn't reached target state in time)
  esp_timer_create_args_t jamTimer_arg = {
    .callback = handleJamTimer,
    .arg = this,
    .name = "doorJamTimer"
  };
  esp_timer_create(&jamTimer_arg, &m_jamTimer);

  // Create pulse timer (for momentary relay pulse)
  esp_timer_create_args_t pulseTimer_arg = {
    .callback = handlePulseTimer,
    .arg = this,
    .name = "doorPulseTimer"
  };
  esp_timer_create(&pulseTimer_arg, &m_pulseTimer);

  // Create sensor poll timer (periodic check of door position)
  esp_timer_create_args_t sensorPollTimer_arg = {
    .callback = handleSensorPollTimer,
    .arg = this,
    .name = "doorSensorPollTimer"
  };
  esp_timer_create(&sensorPollTimer_arg, &m_sensorPollTimer);
}

/**
 * @brief Destructor - clean up timers and event subscriptions.
 */
GarageDoorManager::~GarageDoorManager() {
  auto& bus = EventBus::Bus::instance();
  bus.unsubscribe(m_override_state_event);
  bus.unsubscribe(m_target_state_event);
  bus.unsubscribe(m_update_state_event);
  bus.unsubscribe(m_nfc_event);
  bus.unsubscribe(m_sensor_event);
  
  auto stopAndDeleteTimer = [](esp_timer_handle_t& timer) {
    if(timer) {
      if(esp_timer_is_active(timer)) esp_timer_stop(timer);
      esp_timer_delete(timer);
      timer = nullptr;
    }
  };
  
  stopAndDeleteTimer(m_transitionTimer);
  stopAndDeleteTimer(m_jamTimer);
  stopAndDeleteTimer(m_pulseTimer);
  stopAndDeleteTimer(m_sensorPollTimer);
}

/**
 * @brief Reads the door position sensor.
 * @return true if door is closed (sensor reads HIGH with pullup), false if open
 */
bool GarageDoorManager::readDoorSensor() const {
    return gpio_get_level(DOOR_SENSOR_PIN) == 1;
}

/**
 * @brief Updates the current state based on sensor reading.
 */
void GarageDoorManager::updateStateFromSensor() {
    bool isClosed = readDoorSensor();
    uint8_t sensorState = isClosed ? DoorState::CLOSED : DoorState::OPEN;
    
    // Only update if we're in a transitional state or state doesn't match
    if (m_currentState == DoorState::OPENING || m_currentState == DoorState::CLOSING) {
        if (sensorState == m_targetState) {
            // Door reached target state
            ESP_LOGI(TAG, "Door reached target state: %d", sensorState);
            m_currentState = sensorState;
            
            // Stop jam timer since we succeeded
            if (esp_timer_is_active(m_jamTimer)) {
                esp_timer_stop(m_jamTimer);
            }
            if (esp_timer_is_active(m_transitionTimer)) {
                esp_timer_stop(m_transitionTimer);
            }
            
            publishState();
        }
    }
}

/**
 * @brief Publishes the current door state to the EventBus.
 */
void GarageDoorManager::publishState() {
    EventDoorState s{
      .currentState = static_cast<uint8_t>(m_currentState),
      .targetState = static_cast<uint8_t>(m_targetState),
      .source = GarageDoorManager::INTERNAL
    };
    std::vector<uint8_t> d;
    alpaca::serialize(s, d);
    event_bus.publish({bus_topic, 0, d.data(), d.size()});
}

/**
 * @brief Sends a momentary pulse to the door control relay.
 */
void GarageDoorManager::triggerDoorPulse() {
    ESP_LOGI(TAG, "Triggering door pulse on GPIO %d", DOOR_CONTROL_PIN);
    gpio_set_level(DOOR_CONTROL_PIN, 1);
    esp_timer_start_once(m_pulseTimer, PULSE_DURATION_MS * 1000);  // Convert to microseconds
}

/**
 * @brief Timer callback - ends the momentary pulse.
 */
void GarageDoorManager::handlePulseTimer(void* instance) {
    GarageDoorManager* mgr = static_cast<GarageDoorManager*>(instance);
    gpio_set_level(DOOR_CONTROL_PIN, 0);
    ESP_LOGD(TAG, "Door pulse ended");
}

/**
 * @brief Timer callback - checks door state after expected transition time.
 */
void GarageDoorManager::handleTransitionTimer(void* instance) {
    GarageDoorManager* mgr = static_cast<GarageDoorManager*>(instance);
    ESP_LOGI(TAG, "Transition timer fired, checking sensor...");
    mgr->updateStateFromSensor();
}

/**
 * @brief Timer callback - marks door as jammed if still in transitional state.
 */
void GarageDoorManager::handleJamTimer(void* instance) {
    GarageDoorManager* mgr = static_cast<GarageDoorManager*>(instance);
    
    // If still in a transitional state, mark as jammed/stopped
    if (mgr->m_currentState == DoorState::OPENING || mgr->m_currentState == DoorState::CLOSING) {
        ESP_LOGW(TAG, "Door jam timeout! Marking as STOPPED");
        mgr->m_currentState = DoorState::STOPPED;
        mgr->publishState();
    }
}

/**
 * @brief Timer callback - periodic sensor poll during transitions.
 */
void GarageDoorManager::handleSensorPollTimer(void* instance) {
    GarageDoorManager* mgr = static_cast<GarageDoorManager*>(instance);
    
    if (mgr->m_currentState == DoorState::OPENING || mgr->m_currentState == DoorState::CLOSING) {
        mgr->updateStateFromSensor();
        
        // If still transitioning, schedule another poll
        if (mgr->m_currentState == DoorState::OPENING || mgr->m_currentState == DoorState::CLOSING) {
            esp_timer_start_once(mgr->m_sensorPollTimer, 500000);  // Poll every 500ms
        }
    }
}

/**
 * @brief Subscribes to NFC events and initializes GPIO pins.
 */
void GarageDoorManager::begin() {
  // Initialize door sensor pin (GPIO 15) as input with pull-up
  gpio_config_t sensor_conf = {
    .pin_bit_mask = (1ULL << DOOR_SENSOR_PIN),
    .mode = GPIO_MODE_INPUT,
    .pull_up_en = GPIO_PULLUP_ENABLE,
    .pull_down_en = GPIO_PULLDOWN_DISABLE,
    .intr_type = GPIO_INTR_DISABLE
  };
  gpio_config(&sensor_conf);

  // Initialize door control pin (GPIO 2) as output, initially LOW
  gpio_config_t control_conf = {
    .pin_bit_mask = (1ULL << DOOR_CONTROL_PIN),
    .mode = GPIO_MODE_OUTPUT,
    .pull_up_en = GPIO_PULLUP_DISABLE,
    .pull_down_en = GPIO_PULLDOWN_DISABLE,
    .intr_type = GPIO_INTR_DISABLE
  };
  gpio_config(&control_conf);
  gpio_set_level(DOOR_CONTROL_PIN, 0);

  // Read initial state from sensor
  bool isClosed = readDoorSensor();
  m_currentState = isClosed ? DoorState::CLOSED : DoorState::OPEN;
  m_targetState = m_currentState;
  ESP_LOGI(TAG, "Initial door state from sensor: %s", isClosed ? "CLOSED" : "OPEN");

  // Subscribe to NFC events for HomeKey tap
  m_nfc_event = event_bus.subscribe(event_bus.get_topic(NFC_BUS_TOPIC).value_or(EventBus::INVALID_TOPIC), [&](const EventBus::Event& event, void* context){
      if(event.payload_size == 0 || event.payload == nullptr) return;
      std::span<const uint8_t> payload(static_cast<const uint8_t*>(event.payload), event.payload_size);
      std::error_code ec;
      NfcEvent nfc_event = alpaca::deserialize<NfcEvent>(payload, ec);
      if(ec) { ESP_LOGE(TAG, "Failed to deserialize NFC event: %s", ec.message().c_str()); return; }
      ESP_LOGD(TAG, "Received NFC event: %d", nfc_event.type);
      if(nfc_event.type == HOMEKEY_TAP) {
        ESP_LOGI(TAG, "Processing NFC tap request...");
        EventHKTap s = alpaca::deserialize<EventHKTap>(nfc_event.data, ec);
        if (!ec) {
          if (s.status) {
            // Toggle door: if closed -> open, if open/stopped -> close
            if (m_currentState == DoorState::CLOSED || m_currentState == DoorState::CLOSING) {
              setTargetState(DoorState::OPEN, Source::NFC);
            } else {
              setTargetState(DoorState::CLOSED, Source::NFC);
            }
          }
        } else {
          ESP_LOGE(TAG, "Failed to deserialize HomeKey event: %s", ec.message().c_str());
          return;
        }
      }
    });

  // Publish initial state
  EventDoorState s{
    .currentState = static_cast<uint8_t>(m_currentState),
    .targetState = static_cast<uint8_t>(m_targetState),
    .source = GarageDoorManager::INTERNAL
  };
  std::vector<uint8_t> d;
  alpaca::serialize(s, d);
  event_bus.publish({event_bus.get_topic(HARDWARE_ACTION_BUS_TOPIC).value_or(EventBus::INVALID_TOPIC), 0, d.data(), d.size()});
}

/**
 * @brief Gets the current door state.
 * @return int Current door state (OPEN, CLOSED, OPENING, CLOSING, STOPPED)
 */
int GarageDoorManager::getCurrentState() const {
    return m_currentState;
}

/**
 * @brief Retrieves the manager's configured target door state.
 * @return int The target door state (OPEN or CLOSED)
 */
int GarageDoorManager::getTargetState() const {
    return m_targetState;
}

/**
 * @brief Change the door's target state and trigger the door pulse.
 *
 * Updates the stored target state and triggers a momentary pulse to the garage door opener.
 * Sets up transition and jam timers to monitor the operation.
 *
 * @param state Desired target door state (OPEN or CLOSED).
 * @param source Origin of the request.
 */
void GarageDoorManager::setTargetState(uint8_t state, Source source) {
    // Only accept OPEN (0) or CLOSED (1) as target states
    if (state != DoorState::OPEN && state != DoorState::CLOSED) {
        ESP_LOGW(TAG, "Invalid target state: %d. Must be OPEN (0) or CLOSED (1)", state);
        return;
    }

    // Check if door is already at target or already moving toward it
    if ((state == m_targetState && m_currentState == m_targetState) ||
        (state == DoorState::OPEN && m_currentState == DoorState::OPENING) ||
        (state == DoorState::CLOSED && m_currentState == DoorState::CLOSING)) {
        ESP_LOGD(TAG, "Door already at or moving to target state. No action taken.");
        return;
    }

    ESP_LOGI(TAG, "Setting target state to %d (current:%d, prevTarget:%d), from source %d", 
             state, m_currentState, m_targetState, static_cast<int>(source));

    // Stop any existing timers
    if(esp_timer_is_active(m_transitionTimer)) esp_timer_stop(m_transitionTimer);
    if(esp_timer_is_active(m_jamTimer)) esp_timer_stop(m_jamTimer);
    if(esp_timer_is_active(m_sensorPollTimer)) esp_timer_stop(m_sensorPollTimer);

    m_targetState = state;

    // Set transitional state
    if (state == DoorState::OPEN) {
        m_currentState = DoorState::OPENING;
    } else {
        m_currentState = DoorState::CLOSING;
    }

    // Publish the transitional state
    publishState();

    // Trigger the door pulse (momentary contact)
    triggerDoorPulse();

    // Start transition timer to check after expected completion
    esp_timer_start_once(m_transitionTimer, DOOR_TRANSITION_TIME_MS * 1000);

    // Start jam timer
    esp_timer_start_once(m_jamTimer, DOOR_JAM_TIMEOUT_MS * 1000);

    // Start periodic sensor polling
    esp_timer_start_once(m_sensorPollTimer, 500000);  // First poll in 500ms

    // Also publish to hardware action topic for external systems
    EventDoorState s{
      .currentState = m_currentState,
      .targetState = m_targetState,
      .source = GarageDoorManager::INTERNAL
    };
    std::vector<uint8_t> d;
    alpaca::serialize(s, d);
    event_bus.publish({event_bus.get_topic(HARDWARE_ACTION_BUS_TOPIC).value_or(EventBus::INVALID_TOPIC), 0, d.data(), d.size()});
}

/**
 * @brief Apply an external override to the door's current and/or target state.
 *
 * If a provided state equals 255, that state is left unchanged. Stops any active timers,
 * updates the internal current and target states, and publishes the resulting state.
 *
 * @param c_state External current state to apply, or 255 to leave unchanged.
 * @param t_state External target state to apply, or 255 to leave unchanged.
 */
void GarageDoorManager::overrideState(uint8_t c_state, uint8_t t_state) {
    if (c_state == m_currentState && t_state == m_targetState) return;

    ESP_LOGI(TAG, "External source reported new c_state: %d t_state: %d. Overriding internal state.", c_state, t_state);

    m_currentState = c_state != 255 ? c_state : m_currentState;
    m_targetState = t_state != 255 ? t_state : m_targetState;

    // Stop timers since external source is controlling state
    if(m_transitionTimer && esp_timer_is_active(m_transitionTimer)) esp_timer_stop(m_transitionTimer);
    if(m_jamTimer && esp_timer_is_active(m_jamTimer)) esp_timer_stop(m_jamTimer);
    if(m_sensorPollTimer && esp_timer_is_active(m_sensorPollTimer)) esp_timer_stop(m_sensorPollTimer);

    EventDoorState s{
      .currentState = static_cast<uint8_t>(m_currentState),
      .targetState = static_cast<uint8_t>(m_targetState),
      .source = GarageDoorManager::INTERNAL
    };
    std::vector<uint8_t> d;
    alpaca::serialize(s, d);
    event_bus.publish({event_bus.get_topic(HARDWARE_ACTION_BUS_TOPIC).value_or(EventBus::INVALID_TOPIC), 0, d.data(), d.size()});
    event_bus.publish({bus_topic, 0, d.data(), d.size()});
}
