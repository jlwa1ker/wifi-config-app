/*
 * Copyright (C) 2025 James L. Walker, Kiro (AI Assistant)
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */
#ifndef WIFI_RECONNECT_LOGIC_H
#define WIFI_RECONNECT_LOGIC_H

/**
 * Pure, testable logic for WiFi reconnection scheduling.
 *
 * The state machine tracks whether WiFi is connected or disconnected and
 * schedules reconnection attempts with a backoff delay after failures.
 * This header has no Arduino dependencies.
 *
 * States:
 *   WIFI_CONNECTED      WiFi is connected, normal operation
 *   WIFI_DISCONNECTED   WiFi lost, ready to attempt reconnection
 *   WIFI_RECONNECTING   Reconnection attempt in progress (blocking)
 *   WIFI_BACKOFF        Reconnection failed, waiting before next attempt
 */

// Backoff delay after a failed reconnection attempt (30 seconds)
#define WIFI_RECONNECT_BACKOFF_MS 30000UL

enum WifiReconnectState {
    WIFI_CONNECTED,
    WIFI_DISCONNECTED,
    WIFI_RECONNECTING,
    WIFI_BACKOFF
};

struct WifiReconnectData {
    WifiReconnectState state;
    unsigned long backoffStartMs;  // millis() when backoff started
};

/**
 * Initialize the reconnection state machine to CONNECTED.
 */
inline void wifiReconnect_init(WifiReconnectData& data) {
    data.state = WIFI_CONNECTED;
    data.backoffStartMs = 0;
}

/**
 * Notify the state machine that WiFi is currently connected.
 * Transitions from any state to CONNECTED.
 */
inline void wifiReconnect_connected(WifiReconnectData& data) {
    data.state = WIFI_CONNECTED;
}

/**
 * Notify the state machine that WiFi is currently disconnected.
 * Transitions CONNECTED -> DISCONNECTED. Other states unchanged.
 */
inline void wifiReconnect_disconnected(WifiReconnectData& data) {
    if (data.state == WIFI_CONNECTED) {
        data.state = WIFI_DISCONNECTED;
    }
}

/**
 * Check if a reconnection attempt should be made now.
 * Returns true when in DISCONNECTED state, or in BACKOFF and the delay has elapsed.
 */
inline bool wifiReconnect_shouldAttempt(const WifiReconnectData& data, unsigned long now_ms) {
    if (data.state == WIFI_DISCONNECTED) {
        return true;
    }
    if (data.state == WIFI_BACKOFF) {
        return (now_ms - data.backoffStartMs) >= WIFI_RECONNECT_BACKOFF_MS;
    }
    return false;
}

/**
 * Mark that a reconnection attempt is starting.
 * Transitions DISCONNECTED or BACKOFF -> RECONNECTING.
 */
inline void wifiReconnect_attemptStarted(WifiReconnectData& data) {
    data.state = WIFI_RECONNECTING;
}

/**
 * Mark that a reconnection attempt succeeded.
 * Transitions RECONNECTING -> CONNECTED.
 */
inline void wifiReconnect_attemptSucceeded(WifiReconnectData& data) {
    data.state = WIFI_CONNECTED;
}

/**
 * Mark that a reconnection attempt failed.
 * Transitions RECONNECTING -> BACKOFF and records the start time.
 */
inline void wifiReconnect_attemptFailed(WifiReconnectData& data, unsigned long now_ms) {
    data.state = WIFI_BACKOFF;
    data.backoffStartMs = now_ms;
}

/**
 * Check if WiFi is currently disconnected (for status display).
 * Returns true in DISCONNECTED, RECONNECTING, or BACKOFF states.
 */
inline bool wifiReconnect_isDisconnected(const WifiReconnectData& data) {
    return data.state != WIFI_CONNECTED;
}

#endif // WIFI_RECONNECT_LOGIC_H
