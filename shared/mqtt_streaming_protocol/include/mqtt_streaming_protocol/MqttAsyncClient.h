#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <string>

#include "MQTTAsync.h"
#include "MqttMessage.h"

namespace mqtt {

enum class MqttConnectionStatus {
    not_connected,
    connected,
    pending,
};

class MqttAsyncClient final {
public:
    using MsgArrivedCb_type = void(const MqttAsyncClient &, mqtt::MqttMessage &msg);

    struct CmdResultWithToken
    {
        bool success = false;
        std::string msg;
        int token = 0;

        CmdResultWithToken()
            : success(false),
              msg(""),
              token(0)
        {
        }
        CmdResultWithToken(bool success)
            : success(success),
              msg(""),
              token(0)
        {
        }

        CmdResultWithToken(bool success, const std::string& msg)
            : success(success),
              msg(msg),
              token(0)
        {
        }

        CmdResultWithToken(bool success, const std::string& msg, int token)
            : success(success),
              msg(msg),
              token(token)
        {
        }
    };

    MqttAsyncClient();
    MqttAsyncClient(std::string serverUrl, std::string clientId, bool cleanSession);
    MqttAsyncClient(const MqttAsyncClient &) = delete;
    MqttAsyncClient &operator=(const MqttAsyncClient &) = delete;
    MqttAsyncClient(MqttAsyncClient &&) = delete;
    MqttAsyncClient &operator=(MqttAsyncClient &&) = delete;
    ~MqttAsyncClient();

    CmdResultWithToken connect();
    CmdResultWithToken disconnect();
    bool syncDisconnect(int timeoutMs);

    CmdResultWithToken publish(const std::string &topic,
                 void *data,
                 size_t dataLen,
                 int qos = 1,
                 bool retained = false);

    CmdResultWithToken subscribe(std::string topic, int qos);
    CmdResultWithToken unsubscribe(std::string topic);
    CmdResultWithToken unsubscribe(const std::vector<std::string>& topics);
    // Owners of the same topic share one subscription at the broker. It has their highest QoS and ends with the last owner.
    // The broker gets changes without a connection as soon as the client is connected.
    CmdResultWithToken addSubscription(const std::string& topic, int qos, const void* owner, std::function<MsgArrivedCb_type> cb);
    // The token is 0 for a topic with other owners and without a connection.
    CmdResultWithToken removeSubscription(const std::string& topic, const void* owner);
    CmdResultWithToken waitForCompletion(int token, unsigned long toutMs);

    /// Called with the result of connecting: on every successful (re)connection, with the code MQTTASYNC_SUCCESS;
    /// and once per `connect`, for its first failed attempt (the automatic reconnect then retries without
    /// reporting), with the failure code - the MQTT 3.1.1 CONNACK return code when the broker rejected the connection,
    /// otherwise a Paho client error code - and the failure message (empty when none).
    void setConnectedCb(std::function<void(int, std::string)> cb);

    void setMessageArrivedCb(std::string topic, std::function<MsgArrivedCb_type> cb);
    void setMessageArrivedCb(std::vector<std::string> topics, std::function<MsgArrivedCb_type> cb);
    void setMessageArrivedCb(std::function<MsgArrivedCb_type> cb);
    void setDisconnectCb(std::function<void(bool)> cb);
    void setConnectionLostCb(std::function<void(std::string)> cb);
    void setSentCb(std::function<void(int, bool)> cb);
    void setUnsubscribeCb(std::function<void(int, bool)> cb);
    void setDeliveryCompletedCb(std::function<void(int)> cb);

    void setServerURL(std::string serverUrl);
    std::string getServerUrl() const;
    void setUsernamePasswrod(std::string username, std::string password);
    void setClientId(std::string clientId);
    MqttConnectionStatus isConnected() const;

    // Whether a connect failure code is the broker rejecting the credentials: MQTT 3.1.1 CONNACK return codes 4 (bad user name or
    // password) and 5 (not authorized).
    static bool isAuthenticationRejected(int code);
    // The meaning of a connect failure code: an MQTT 3.1.1 CONNACK return code (1-5) or a Paho client error code
    static std::string connectFailureCodeToString(int code);

private:
    struct Subscription
    {
        int qos;
        std::function<MsgArrivedCb_type> cb;
    };

    std::string serverUrl;
    std::string clientId;
    std::string username;
    std::string password;

    std::atomic<bool> pendingConnect;

    MQTTAsync client;
    MQTTAsync_connectOptions connOpts;
    MQTTAsync_disconnectOptions disconnOpts;
    MQTTAsync_createOptions createOpts;

    // Keeps the changes of `subscriptions` and the commands to the broker in the same order.
    // `cbMtx` could cause a deadlock: Paho holds its own lock during the callbacks and needs it for the commands.
    std::mutex subscriptionMtx;
    std::recursive_mutex cbMtx;

    std::function<void(int, std::string)> onConnectedCb;
    std::function<void(int, bool)> onSentCb;
    std::function<void(int, bool)> onUnsubscribeCb;
    std::function<void(bool)> onDisconnectCb;
    std::function<void(bool)> onInternalDisconnectCb;
    std::function<void(std::string)> onConnectionLostCb;
    std::function<void(int)> onDeliveryCompletedCb;
    std::function<MsgArrivedCb_type> onMsgArrivedCmnCb;
    std::unordered_map<std::string, std::function<MsgArrivedCb_type>> onMsgArrivedCbs;
    std::unordered_map<std::string, std::unordered_map<const void*, Subscription>> subscriptions;
    // Topics without an answer of the broker and the token of their last command. It is 0 as long as the command isn't sent.
    std::unordered_map<std::string, int> unconfirmedTopics;
    int confirmedToken = 0;

    // Only used in the callbacks of Paho
    bool sessionPresent = false;
    bool renewConnectCbs = false;

    std::scoped_lock<std::recursive_mutex> getCbLock();
    CmdResultWithToken updateSubscription(const std::string& topic);
    void restoreSubscriptions();

    static void onDeliveryCompleted(void *context, MQTTAsync_token token);
    static void onConnected(void *context, char *cause);
    static void onConnectionLost(void *context, char *cause);
    static int onMsgArrived(void *context,
                            char *topicName,
                            int topicLen,
                            MQTTAsync_message *message);
    static void onSendSuccess(void *context, MQTTAsync_successData *data);
    static void onSendFailure(void *context, MQTTAsync_failureData *data);
    static void onConnectSuccess(void *context, MQTTAsync_successData *data);
    static void onConnectFailure(void *context, MQTTAsync_failureData *data);
    static int onUpdateConnectOptions(void *context, MQTTAsync_connectData *data);
    static void onDisconnectSuccess(void *context, MQTTAsync_successData *data);
    static void onDisconnectFailure(void *context, MQTTAsync_failureData *data);
    static void onSubscribeSuccess(void *context, MQTTAsync_successData *response);
    static void onSubscribeFailure(void *context, MQTTAsync_failureData *response);
    static void onUnsubscribeSuccess(void *context, MQTTAsync_successData *response);
    static void onUnsubscribeFailure(void *context, MQTTAsync_failureData *response);
    static void onSubscriptionConfirmed(void *context, MQTTAsync_successData *response);
};
} // namespace mqtt
