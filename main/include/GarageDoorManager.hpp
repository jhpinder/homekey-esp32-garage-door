#pragma once
#include "config.hpp"
#include "esp_timer.h"
#include "event_bus.hpp"
#include "driver/gpio.h"
class HardwareManager;
class ConfigManager;

namespace espConfig { struct misc_config_t; struct actions_config_t; };

/**
 * @class GarageDoorManager
 * @brief Manages the state and core logic of the garage door mechanism.
 *
 * This class is the single source of truth for the door's state (Open, Closed, Opening, Closing, Stopped).
 * It receives commands from various sources (HomeKit, MQTT, NFC) and orchestrates the
 * necessary actions, including controlling the physical hardware and managing timers.
 * 
 * The garage door uses:
 * - GPIO 15 as input for position sensor (HIGH=closed, LOW=open)
 * - GPIO 2 as output for momentary pulse to trigger door opener
 * - 10 second expected transition time
 * - 15 second timeout before marking as jammed/stopped
 */
class GarageDoorManager {
public:
    /**
     * @enum Source
     * @brief Defines the origin of a door command, allowing for different logic paths.
     */
    enum Source {
        INTERNAL,
        HOMEKIT,
        NFC,
        MQTT,
    };

    /**
     * @enum DoorState
     * @brief HomeKit-compatible garage door states
     * These values match the HomeKit CurrentDoorState and TargetDoorState characteristic values
     */
    enum DoorState { 
        OPEN = 0,      // Door is fully open
        CLOSED = 1,    // Door is fully closed
        OPENING = 2,   // Door is actively opening
        CLOSING = 3,   // Door is actively closing
        STOPPED = 4,   // Door stopped mid-transition (jammed)
        UNKNOWN = 255  // Unknown state
    };

    // GPIO pin definitions for garage door
    static constexpr gpio_num_t DOOR_SENSOR_PIN = GPIO_NUM_15;  // Input: door position sensor
    static constexpr gpio_num_t DOOR_CONTROL_PIN = GPIO_NUM_2;  // Output: relay/dry contact trigger

    // Timing constants (in milliseconds)
    static constexpr uint32_t DOOR_TRANSITION_TIME_MS = 10000;  // Expected time to fully open/close
    static constexpr uint32_t DOOR_JAM_TIMEOUT_MS = 15000;      // Time before declaring jammed
    static constexpr uint32_t PULSE_DURATION_MS = 200;          // Momentary pulse duration

    /**
     * @brief Constructs the GarageDoorManager.
     * @param miscConfig Reference to misc configuration.
     * @param actionsConfig Reference to actions configuration.
     */
    GarageDoorManager(const espConfig::misc_config_t& miscConfig, const espConfig::actions_config_t& actionsConfig);
    
    /**
     * @brief Releases GarageDoorManager resources and unsubscribes its event handlers.
     */
    ~GarageDoorManager();

    /**
     * @brief Initializes the door state based on sensor reading.
     */
    void begin();

    // --- State Getters ---
    int getCurrentState() const;
    int getTargetState() const;

    // --- Command Methods ---

    /**
     * @brief Sets the intended target state of the door, triggering a physical action.
     * @param state The desired state (OPEN or CLOSED).
     * @param source The origin of the command.
     */
    void setTargetState(uint8_t state, Source source);

    /**
     * @brief Forces the manager's internal state to match an external report.
     * This method updates the state WITHOUT triggering a physical action.
     * @param cstate The new current state
     * @param tstate The new target state
     */
    void overrideState(uint8_t cstate, uint8_t tstate);

    /**
     * @brief Reads the current door position from the sensor.
     * @return true if door is closed (sensor HIGH), false if open (sensor LOW)
     */
    bool readDoorSensor() const;

private:
    const espConfig::misc_config_t& m_miscConfig;
    const espConfig::actions_config_t& m_actionsConfig;

    uint8_t m_currentState;
    uint8_t m_targetState;
    
    EventBus::SubscriberHandle m_override_state_event;
    EventBus::SubscriberHandle m_target_state_event;
    EventBus::SubscriberHandle m_update_state_event;
    EventBus::SubscriberHandle m_nfc_event;
    EventBus::SubscriberHandle m_sensor_event;

    esp_timer_handle_t m_transitionTimer = nullptr;
    esp_timer_handle_t m_jamTimer = nullptr;
    esp_timer_handle_t m_pulseTimer = nullptr;
    esp_timer_handle_t m_sensorPollTimer = nullptr;

    /**
     * @brief Sends a momentary pulse to the door control relay.
     */
    void triggerDoorPulse();

    /**
     * @brief Updates current state based on sensor reading.
     */
    void updateStateFromSensor();

    /**
     * @brief Publishes door state change to EventBus.
     */
    void publishState();

    static void handleTransitionTimer(void* instance);
    static void handleJamTimer(void* instance);
    static void handlePulseTimer(void* instance);
    static void handleSensorPollTimer(void* instance);

    static const char* TAG;
    const EventBus::TopicHandle bus_topic;
};
