/*
 * Copyright (C) 2025 James L. Walker, Kiro (AI Assistant)
 *
 * Tests for the WiFi reconnection state machine logic.
 */
#include <catch2/catch_test_macros.hpp>
#include <rapidcheck.h>
#include <rapidcheck/catch.h>
#include "../include/wifi_reconnect_logic.h"

TEST_CASE("WiFi reconnect: init starts in CONNECTED state", "[Feature: wifi-reconnect]") {
    WifiReconnectData data;
    wifiReconnect_init(data);
    
    REQUIRE(data.state == WIFI_CONNECTED);
    REQUIRE_FALSE(wifiReconnect_isDisconnected(data));
}

TEST_CASE("WiFi reconnect: disconnected transitions from CONNECTED", "[Feature: wifi-reconnect]") {
    WifiReconnectData data;
    wifiReconnect_init(data);
    
    wifiReconnect_disconnected(data);
    
    REQUIRE(data.state == WIFI_DISCONNECTED);
    REQUIRE(wifiReconnect_isDisconnected(data));
}

TEST_CASE("WiFi reconnect: shouldAttempt is true when DISCONNECTED", "[Feature: wifi-reconnect]") {
    WifiReconnectData data;
    wifiReconnect_init(data);
    wifiReconnect_disconnected(data);
    
    REQUIRE(wifiReconnect_shouldAttempt(data, 0));
    REQUIRE(wifiReconnect_shouldAttempt(data, 1000));
    REQUIRE(wifiReconnect_shouldAttempt(data, 1000000));
}

TEST_CASE("WiFi reconnect: shouldAttempt is false when CONNECTED", "[Feature: wifi-reconnect]") {
    WifiReconnectData data;
    wifiReconnect_init(data);
    
    REQUIRE_FALSE(wifiReconnect_shouldAttempt(data, 0));
    REQUIRE_FALSE(wifiReconnect_shouldAttempt(data, 1000));
}

TEST_CASE("WiFi reconnect: successful reconnection returns to CONNECTED", "[Feature: wifi-reconnect]") {
    WifiReconnectData data;
    wifiReconnect_init(data);
    wifiReconnect_disconnected(data);
    wifiReconnect_attemptStarted(data);
    
    REQUIRE(data.state == WIFI_RECONNECTING);
    
    wifiReconnect_attemptSucceeded(data);
    
    REQUIRE(data.state == WIFI_CONNECTED);
    REQUIRE_FALSE(wifiReconnect_isDisconnected(data));
}

TEST_CASE("WiFi reconnect: failed reconnection enters BACKOFF", "[Feature: wifi-reconnect]") {
    WifiReconnectData data;
    wifiReconnect_init(data);
    wifiReconnect_disconnected(data);
    wifiReconnect_attemptStarted(data);
    
    unsigned long failTime = 10000;
    wifiReconnect_attemptFailed(data, failTime);
    
    REQUIRE(data.state == WIFI_BACKOFF);
    REQUIRE(data.backoffStartMs == failTime);
    REQUIRE(wifiReconnect_isDisconnected(data));
}

TEST_CASE("WiFi reconnect: backoff respects 30-second delay", "[Feature: wifi-reconnect]") {
    WifiReconnectData data;
    wifiReconnect_init(data);
    wifiReconnect_disconnected(data);
    wifiReconnect_attemptStarted(data);
    
    unsigned long failTime = 10000;
    wifiReconnect_attemptFailed(data, failTime);
    
    // Should NOT attempt before 30 seconds
    REQUIRE_FALSE(wifiReconnect_shouldAttempt(data, failTime));
    REQUIRE_FALSE(wifiReconnect_shouldAttempt(data, failTime + 1000));
    REQUIRE_FALSE(wifiReconnect_shouldAttempt(data, failTime + 29999));
    
    // Should attempt at exactly 30 seconds and after
    REQUIRE(wifiReconnect_shouldAttempt(data, failTime + 30000));
    REQUIRE(wifiReconnect_shouldAttempt(data, failTime + 31000));
    REQUIRE(wifiReconnect_shouldAttempt(data, failTime + 100000));
}

TEST_CASE("WiFi reconnect: connected() resets from any state", "[Feature: wifi-reconnect]") {
    WifiReconnectData data;
    
    // From DISCONNECTED
    wifiReconnect_init(data);
    wifiReconnect_disconnected(data);
    wifiReconnect_connected(data);
    REQUIRE(data.state == WIFI_CONNECTED);
    
    // From BACKOFF
    wifiReconnect_init(data);
    wifiReconnect_disconnected(data);
    wifiReconnect_attemptStarted(data);
    wifiReconnect_attemptFailed(data, 1000);
    wifiReconnect_connected(data);
    REQUIRE(data.state == WIFI_CONNECTED);
    
    // From RECONNECTING
    wifiReconnect_init(data);
    wifiReconnect_disconnected(data);
    wifiReconnect_attemptStarted(data);
    wifiReconnect_connected(data);
    REQUIRE(data.state == WIFI_CONNECTED);
}

TEST_CASE("WiFi reconnect: disconnected() only transitions from CONNECTED", "[Feature: wifi-reconnect]") {
    WifiReconnectData data;
    
    // From BACKOFF - should stay in BACKOFF
    wifiReconnect_init(data);
    wifiReconnect_disconnected(data);
    wifiReconnect_attemptStarted(data);
    wifiReconnect_attemptFailed(data, 1000);
    REQUIRE(data.state == WIFI_BACKOFF);
    
    wifiReconnect_disconnected(data);
    REQUIRE(data.state == WIFI_BACKOFF);  // Unchanged
    
    // From RECONNECTING - should stay in RECONNECTING
    wifiReconnect_init(data);
    wifiReconnect_disconnected(data);
    wifiReconnect_attemptStarted(data);
    REQUIRE(data.state == WIFI_RECONNECTING);
    
    wifiReconnect_disconnected(data);
    REQUIRE(data.state == WIFI_RECONNECTING);  // Unchanged
}

// Property-based test: backoff is never due before the configured delay
TEST_CASE("Property: backoff is never due before WIFI_RECONNECT_BACKOFF_MS", "[Feature: wifi-reconnect][Property]") {
    rc::check("backoff respects minimum delay", [](unsigned long failTime, unsigned long elapsed) {
        // Constrain elapsed to be less than backoff period
        elapsed = elapsed % WIFI_RECONNECT_BACKOFF_MS;
        
        WifiReconnectData data;
        wifiReconnect_init(data);
        wifiReconnect_disconnected(data);
        wifiReconnect_attemptStarted(data);
        wifiReconnect_attemptFailed(data, failTime);
        
        // Check time is before the backoff period ends (handling wrap-around)
        unsigned long checkTime = failTime + elapsed;
        
        RC_ASSERT(!wifiReconnect_shouldAttempt(data, checkTime));
    });
}

// Property-based test: backoff is always due at or after the configured delay
TEST_CASE("Property: backoff is due at or after WIFI_RECONNECT_BACKOFF_MS", "[Feature: wifi-reconnect][Property]") {
    rc::check("backoff expires after delay", [](unsigned long failTime, unsigned long extraMs) {
        // Constrain extra time to reasonable range to avoid overflow issues
        extraMs = extraMs % 1000000UL;
        
        WifiReconnectData data;
        wifiReconnect_init(data);
        wifiReconnect_disconnected(data);
        wifiReconnect_attemptStarted(data);
        wifiReconnect_attemptFailed(data, failTime);
        
        unsigned long checkTime = failTime + WIFI_RECONNECT_BACKOFF_MS + extraMs;
        
        RC_ASSERT(wifiReconnect_shouldAttempt(data, checkTime));
    });
}
