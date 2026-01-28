# HomeKey-ESP32 Multi-Door Access Control System

## Hardware Selection

### Recommended Board: Olimex ESP32-POE-ISO
**Status:** ✅ Fully Compatible

**Specifications:**
- ESP32-WROOM-32 module
- LAN8710 Ethernet PHY (RMII interface)
- 802.3af/at PoE with 3000VDC galvanic isolation
- Single-cable power + data solution

**Ethernet Configuration:**
```
PHY Type: LAN8720 (use this setting for LAN8710)
PHY Address: 0
MDC Pin: GPIO 23
MDIO Pin: GPIO 18
Power Pin: GPIO 5
Clock Mode: GPIO17_OUT
```

**PN532 NFC Module Wiring (SPI):**
```
VCC  → 3.3V
GND  → GND
MISO → GPIO 15
MOSI → GPIO 2
SCK  → GPIO 14
SS   → GPIO 13
RST  → GPIO 4
```

**Avoid these GPIOs** (used by Ethernet): 0, 5, 17, 18, 19, 21, 22, 23, 25, 26, 27

---

## Converting Lock to Garage Door

### Files to Modify

#### 1. **main/HKServices.cpp** - Change Service Type

```cpp
// BEFORE (Lock):
struct HKLock : Service::LockMechanism {
    SpanCharacteristic *lockCurrentState;
    SpanCharacteristic *lockTargetState;
    
    HKLock() : Service::LockMechanism() {
        lockCurrentState = new Characteristic::LockCurrentState(1); // 1=Secured
        lockTargetState = new Characteristic::LockTargetState(1);
    }
}

// AFTER (Garage Door):
struct HKGarageDoor : Service::GarageDoorOpener {
    SpanCharacteristic *current;
    SpanCharacteristic *target;
    SpanCharacteristic *obstruction;
    
    HKGarageDoor() : Service::GarageDoorOpener() {
        current = new Characteristic::CurrentDoorState(1);      // 1=Closed
        target = new Characteristic::TargetDoorState(1);        // 1=Closed
        obstruction = new Characteristic::ObstructionDetected(false);
    }
    
    boolean update() override {
        if (target->updated()) {
            int newTarget = target->getNewVal();
            // 0=Open request, 1=Close request
            // Trigger door mechanism via DoorManager
        }
        return true;
    }
}
```

#### 2. **main/HomeKitLock.cpp/.h** → Rename to **HomeKitGarage.cpp/.h**

```cpp
// HomeKitGarage.h
class HomeKitGarage {
public:
    void setup();
    void updateCurrentState(uint8_t state);  // 0-4 for garage states
    void updateTargetState(uint8_t state);
    void setObstruction(boolean detected);
};

// HomeKitGarage.cpp
void HomeKitGarage::setup() {
    homeSpan.begin(Category::GarageDoorOpeners, "HomeKey Garage");
    
    new SpanAccessory();
    new Service::AccessoryInformation();
    new Characteristic::Identify();
    new Characteristic::Name("Garage Door");
    new HKGarageDoor();
}
```

#### 3. **main/LockManager.cpp/.h** → Rename to **DoorManager.cpp/.h**

```cpp
// DoorManager.h
enum class DoorState : uint8_t {
    OPEN = 0,
    CLOSED = 1,
    OPENING = 2,
    CLOSING = 3,
    STOPPED = 4
};

class DoorManager {
private:
    DoorState currentState = DoorState::CLOSED;
    DoorState targetState = DoorState::CLOSED;
    
public:
    void setState(DoorState state);
    void handleHomeKeyAuth();  // Called on NFC success
    void openDoor();
    void closeDoor();
    void stopDoor();
    DoorState getCurrentState();
};

// DoorManager.cpp
void DoorManager::handleHomeKeyAuth() {
    if (currentState == DoorState::CLOSED) {
        openDoor();
    } else if (currentState == DoorState::OPEN) {
        closeDoor();
    }
}

void DoorManager::openDoor() {
    targetState = DoorState::OPEN;
    currentState = DoorState::OPENING;
    
    homeKitGarage->updateCurrentState(static_cast<uint8_t>(currentState));
    homeKitGarage->updateTargetState(static_cast<uint8_t>(targetState));
    
    hardwareManager->triggerDoorOpen();
    
    // After door opens (use timer or limit switch):
    // currentState = DoorState::OPEN;
    // homeKitGarage->updateCurrentState(0);
}
```

#### 4. **main/main.cpp** - Update Initialization

```cpp
#include "HomeKitGarage.h"
#include "DoorManager.h"

void setup() {
    // ... existing setup
    
    homeKitGarage.setup();  // Changed from homeKitLock
    doorManager.init();     // Changed from lockManager
}
```

#### 5. **Update Category**

```cpp
homeSpan.begin(Category::GarageDoorOpeners, "HomeKey Garage Door");
```

#### 6. **Update MQTT Topics**

```cpp
"homekey/door/current_state"
"homekey/door/target_state"
"homekey/door/obstruction"
```

### State Management

```
HomeKey Tap → NFC Auth Success → DoorManager::handleHomeKeyAuth()
                                        ↓
                    Check: CLOSED or OPEN?
                        ↓               ↓
                  openDoor()      closeDoor()
                        ↓               ↓
                Set OPENING state   Set CLOSING state
                        ↓               ↓
                Trigger relay       Trigger relay
                        ↓               ↓
                Set OPEN state      Set CLOSED state
```

---

## Multi-Door Access Control Architecture

### Access Control Layers

**Tier 1: HomeKeys (iPhones/Apple Watches)**
- Managed through Apple Home app (per-user, per-door)
- Cannot be programmatically controlled
- Cryptographically secure (Secure Element)

**Tier 2: Physical NFC Cards**
- Any NTAG/Mifare card (~$0.50 each)
- Fully programmable access control
- Centrally managed

### Apple Home Native Access Control

**Per-Door Restrictions (Built-in):**
```
Home app → Settings → People
├─ Person A: Front Door + Garage
├─ Person B: Guest Bedroom only
└─ Person C: All doors
```

No custom service needed for HomeKey access restrictions.

### Physical Card Management

**MQTT Flow:**
```
1. Unknown card tap → MQTT: {"uid": "04:AB:CD:EF", "atqa": "...", "sak": "..."}
2. Management service checks database
3. If authorized → publish unlock command
4. Log access event
```

---

## Centralized Management Service

### Purpose
- **Physical cards:** Full programmatic control (add/remove/restrict)
- **HomeKeys:** Audit logging only (cannot control access)
- **Unified dashboard:** View all access events

### Architecture

```
┌─────────────────────────────────────────────┐
│         Management Service                   │
│  ┌────────────────────────────────────┐     │
│  │  FastAPI / Node.js Backend         │     │
│  │  ├─ SQLite/PostgreSQL Database     │     │
│  │  ├─ MQTT Client (all doors)        │     │
│  │  ├─ Authorization Engine           │     │
│  │  └─ Audit Logger                   │     │
│  └────────────────────────────────────┘     │
│  ┌────────────────────────────────────┐     │
│  │  Web Dashboard                      │     │
│  │  ├─ User Management                │     │
│  │  ├─ Card Assignment                │     │
│  │  ├─ Access Logs                    │     │
│  │  └─ Real-time Monitoring           │     │
│  └────────────────────────────────────┘     │
└─────────────────────────────────────────────┘
              ↓ MQTT ↓
┌──────────┬──────────┬──────────┬──────────┐
│  Door 1  │  Door 2  │  Door 3  │  Door 4  │
│ ESP32-   │ ESP32-   │ ESP32-   │ ESP32-   │
│ POE-ISO  │ POE-ISO  │ POE-ISO  │ POE-ISO  │
└──────────┴──────────┴──────────┴──────────┘
```

### Enhanced Authorization (Optional)

**Modify NfcManager.cpp** to call central service after HomeKey authentication:

```cpp
// After successful HomeKey crypto validation
if (homekey_authenticated) {
    String endpoint_id = "front_door_reader_01";
    String key_id = extractKeyIdentifier(nfc_data);
    
    // Generate HMAC token (prevent spoofing)
    uint32_t timestamp = getCurrentEpochTime();
    String payload = endpoint_id + key_id + String(timestamp);
    String hmac = generateHMAC(payload, PSK);
    
    // Call authorization service
    HTTPClient http;
    http.begin("https://access.local/api/authorize");
    http.addHeader("Content-Type", "application/json");
    
    String body = "{\"endpoint\":\"" + endpoint_id + 
                  "\",\"key_id\":\"" + key_id +
                  "\",\"timestamp\":" + timestamp +
                  ",\"hmac\":\"" + hmac + "\"}";
    
    int status = http.POST(body);
    
    if (status == 200) {
        unlockDoor();
        logAccess(key_id, "granted");
    } else {
        denyAccess();
        logAccess(key_id, "denied");
    }
}
```

### Management Service Endpoint

```python
# FastAPI example
@app.post("/api/authorize")
def authorize_access(req: AuthRequest):
    # Verify HMAC (prevent replay/spoofing)
    if not verify_hmac(req.hmac, req.endpoint, req.key_id, 
                       req.timestamp, PSK):
        return JSONResponse(status_code=403, 
                          content={"error": "Invalid signature"})
    
    # Check timestamp (prevent replay - 5 min window)
    if abs(time.time() - req.timestamp) > 300:
        return JSONResponse(status_code=403, 
                          content={"error": "Expired timestamp"})
    
    # Query authorization database
    if db.is_allowed(key_id=req.key_id, endpoint=req.endpoint):
        log_access(req.key_id, req.endpoint, "granted")
        return {"status": "authorized"}
    else:
        log_access(req.key_id, req.endpoint, "denied")
        return JSONResponse(status_code=403, 
                          content={"error": "Access denied"})
```

### Database Schema

```sql
-- Users/Keys
CREATE TABLE users (
    id INTEGER PRIMARY KEY,
    name TEXT NOT NULL,
    homekey_id TEXT UNIQUE,  -- Extracted from HomeKey transaction
    created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP
);

-- Physical Cards
CREATE TABLE cards (
    id INTEGER PRIMARY KEY,
    uid TEXT UNIQUE NOT NULL,
    user_id INTEGER,
    description TEXT,
    active BOOLEAN DEFAULT 1,
    FOREIGN KEY (user_id) REFERENCES users(id)
);

-- Endpoints (Readers/Doors)
CREATE TABLE endpoints (
    id TEXT PRIMARY KEY,      -- "front_door_reader_01"
    name TEXT NOT NULL,       -- "Front Door"
    location TEXT
);

-- Access Control
CREATE TABLE access_rules (
    user_id INTEGER,
    endpoint_id TEXT,
    allowed BOOLEAN DEFAULT 1,
    start_time TIME,          -- Optional time windows
    end_time TIME,
    FOREIGN KEY (user_id) REFERENCES users(id),
    FOREIGN KEY (endpoint_id) REFERENCES endpoints(id)
);

-- Audit Log
CREATE TABLE access_log (
    id INTEGER PRIMARY KEY,
    timestamp TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
    user_id INTEGER,
    endpoint_id TEXT,
    method TEXT,              -- "homekey" or "nfc_card"
    result TEXT,              -- "granted" or "denied"
    FOREIGN KEY (user_id) REFERENCES users(id)
);
```

---

## Physical Cards vs HomeKeys

### Capabilities Comparison

| Feature | HomeKey | Physical Card |
|---------|---------|---------------|
| **Cryptographic Security** | ✅ Secure Element | ❌ UID only |
| **Programmatic Add/Remove** | ❌ Manual only | ✅ API control |
| **Central Management** | ❌ Apple Home only | ✅ Full control |
| **Audit Logging** | ✅ Via service | ✅ Via service |
| **Time-based Access** | ❌ Not available | ✅ Custom logic |
| **Cost** | Free (user's phone) | ~$0.50/card |
| **Convenience** | ✅ Always with user | ⚠️ Can be lost |
| **Revocation** | Manual (Apple Home) | Instant (database) |

### Recommended Usage

```
Regular Staff/Members:
└─ HomeKey (self-managed via Apple Home)

Temporary/Contractor Access:
└─ Physical NFC cards (centrally managed)

VIP/Admin:
└─ Both (HomeKey for convenience + backup card)
```

---

## Deployment Considerations

### Network Infrastructure
- **PoE Switch:** 802.3af/at capable
- **MQTT Broker:** Mosquitto on local server/Raspberry Pi
- **Management Service:** Docker container or bare metal
- **Access:** Tailscale or Cloudflare Tunnel (for remote management)

### Security
- **MQTT:** TLS + authentication
- **Management API:** HMAC validation + timestamp verification
- **Network:** VLAN isolation for access control devices
- **Backup:** Regular database backups

### Installation Notes
- Single Cat6 cable per door (PoE carries power + data)
- Mount ESP32-POE-ISO in junction box near door
- Position PN532 reader at comfortable tap height
- 3000VDC isolation protects against ground loops (critical for audio/AV environments)

---

## Building & Flashing

```bash
# Clean build
idf.py fullclean

# Build firmware
idf.py build

# Flash to device
idf.py -p /dev/ttyUSB0 flash monitor
```

---

## Testing Checklist

- [ ] HomeKit shows garage door icon (not lock)
- [ ] Opening/closing states display correctly in Home app
- [ ] HomeKey NFC triggers door action
- [ ] Physical NFC cards publish to MQTT correctly
- [ ] Management service authorizes/denies correctly
- [ ] HMAC validation prevents spoofed requests
- [ ] Timestamp validation prevents replay attacks
- [ ] Audit logs record all access attempts
- [ ] Per-door access restrictions work in Apple Home
- [ ] PoE provides stable power
- [ ] Ethernet connectivity is reliable

---

## Future Enhancements

- [ ] Mobile app for non-Apple users (Android + physical cards)
- [ ] Webhook notifications (Slack/Discord on access events)
- [ ] Video intercom integration
- [ ] Automatic door scheduling (lock at night, etc.)
- [ ] Integration with church management software
- [ ] Occupancy tracking (who's in the building)
- [ ] Emergency lockdown mode (all doors)