// The local notification pipe, \\.\pipe\AirWindows.Notifications.<receiver pid>. It exists only
// while "Let agents read notifications" is on and the licence allows control, or in a
// --selftest-notifications run. Four instances, all created by Start; user-only security;
// remote clients and clients from another Windows session are refused. One request per
// connection (notification_wire.h has the JSON). A waiting request ends within 250 ms when its
// client goes away. It logs who connects (one line per program name per 5-minute summary) and how
// often, never what a record says.
#pragma once
#include <functional>
#include <memory>

class NotificationStore;

class NotificationServer {
public:
    NotificationServer();
    ~NotificationServer();
    NotificationServer(const NotificationServer&) = delete;
    NotificationServer& operator=(const NotificationServer&) = delete;

    // Creates the four pipe instances and their threads. False (logged) when the pipe cannot be
    // created, for example because another server in this process already holds the name.
    bool Start(std::shared_ptr<NotificationStore> store);
    // Answers waiting clients (state off, nothing new, their cursor unchanged), removes the pipe
    // and joins the threads; returns within about 1 s when the clients read their answers.
    void Stop();
    bool Running() const;

    // NotificationServerCheck only: how a client process's Windows session is found. The default
    // is ProcessIdToSessionId. Return false when it cannot be found. Call before Start.
    void SetSessionLookup(std::function<bool(unsigned long pid, unsigned long& session)> lookup);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
