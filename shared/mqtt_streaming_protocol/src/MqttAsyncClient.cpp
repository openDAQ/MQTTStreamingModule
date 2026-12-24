#include "mqtt_streaming_protocol/MqttAsyncClient.h"
#include <future>
#include <thread>

namespace mqtt
{

MqttAsyncClient::MqttAsyncClient()
    : MqttAsyncClient("", "", false)
{
}

MqttAsyncClient::MqttAsyncClient(std::string serverUrl, std::string clientId, bool cleanSession)
    : clientId(clientId),
      username(""),
      password(""),
      pendingConnect(false),
      client(nullptr)
{
    setServerURL(serverUrl);
    connOpts = MQTTAsync_connectOptions_initializer;
    connOpts.cleansession = cleanSession ? 1 : 0;
    connOpts.keepAliveInterval = 20;
    connOpts.connectTimeout = 5;
    connOpts.onSuccess = (MQTTAsync_onSuccess*)&MqttAsyncClient::onConnectSuccess;
    connOpts.onFailure = (MQTTAsync_onFailure*)&MqttAsyncClient::onConnectFailure;
    connOpts.automaticReconnect = true;
    connOpts.minRetryInterval = 1;
    connOpts.maxRetryInterval = 10;
    connOpts.context = this;

    disconnOpts = MQTTAsync_disconnectOptions_initializer;
    disconnOpts.onSuccess = (MQTTAsync_onSuccess*)&MqttAsyncClient::onDisconnectSuccess;
    disconnOpts.onFailure = (MQTTAsync_onFailure*)&MqttAsyncClient::onDisconnectFailure;
    disconnOpts.context = this;

    createOpts = MQTTAsync_createOptions_initializer;
    createOpts.maxBufferedMessages = 1000;
}

MqttAsyncClient::~MqttAsyncClient()
{
    if (client != nullptr)
    {
        destroyClient();
    }
}

MqttAsyncClient::CmdResultWithToken MqttAsyncClient::connect()
{
    if (client != nullptr)
    {
        destroyClient();
    }

    if (serverUrl.empty() || clientId.empty())
    {
        return CmdResultWithToken(false, "serverUrl or clientId is empty");
    }

    int rc = MQTTAsync_createWithOptions(&client, serverUrl.c_str(), clientId.c_str(), MQTTCLIENT_PERSISTENCE_NONE, NULL, &createOpts);

    if (rc != MQTTASYNC_SUCCESS)
    {
        return CmdResultWithToken(false, MQTTAsync_strerror(rc));
    }

    rc = MQTTAsync_setCallbacks(client,
                                this,
                                &MqttAsyncClient::onConnectionLost,
                                &MqttAsyncClient::onMsgArrived,
                                &MqttAsyncClient::onDeliveryCompleted);

    if (rc != MQTTASYNC_SUCCESS)
    {
        return CmdResultWithToken(false, MQTTAsync_strerror(rc));
    }

    rc = MQTTAsync_setConnected(client, this, &MqttAsyncClient::onConnected);
    if (rc != MQTTASYNC_SUCCESS)
    {
        return CmdResultWithToken(false, MQTTAsync_strerror(rc));
    }

    rc = MQTTAsync_connect(client, &connOpts);
    if (rc != MQTTASYNC_SUCCESS)
    {
        return CmdResultWithToken(false, MQTTAsync_strerror(rc));
    }
    pendingConnect = true;
    return CmdResultWithToken(true);
}

MqttAsyncClient::CmdResultWithToken MqttAsyncClient::disconnect()
{
    if (client == nullptr)
        return CmdResultWithToken(true, "The client is null");

    // It is only the result of the request to disconnect (queuing)
    auto status = MQTTAsync_disconnect(client, &disconnOpts);
    bool result = (status == MQTTASYNC_SUCCESS || status == MQTTASYNC_DISCONNECTED);
    return CmdResultWithToken(result, MQTTAsync_strerror(status));
}

bool MqttAsyncClient::syncDisconnect(int timeoutMs)
{
    if (client == nullptr)
        return true;

    // The broker passes on messages with QoS 2 only after the whole exchange. The connection has to stay open until then.
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (hasUnfinishedQos2() && isConnected() == MqttConnectionStatus::connected && std::chrono::steady_clock::now() < end)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    if (isConnected() != MqttConnectionStatus::not_connected)
    {
        std::atomic<bool> done{false};
        std::promise<bool> disconnectedPromise;
        auto disconnectedFuture = disconnectedPromise.get_future();
        {
            auto lock = getCbLock();
            onInternalDisconnectCb = [promise = &disconnectedPromise, &done](bool result)
            {
                bool expected = false;
                if (done.compare_exchange_strong(expected, true))
                    promise->set_value(result);
            };
        }
        if (disconnect().success)
        {
            disconnectedFuture.wait_for(std::chrono::milliseconds(timeoutMs));
        }
        {
            auto lock = getCbLock();
            onInternalDisconnectCb = nullptr;
        }
    }
    if (isConnected() == MqttConnectionStatus::not_connected)
    {
        destroyClient();
        return true;
    }
    else
    {
        return false;
    }
}

MqttConnectionStatus MqttAsyncClient::isConnected() const
{
    if (pendingConnect)
        return MqttConnectionStatus::pending;

    return MQTTAsync_isConnected(client) ? MqttConnectionStatus::connected : MqttConnectionStatus::not_connected;
}

std::scoped_lock<std::recursive_mutex> MqttAsyncClient::getCbLock()
{
    return std::scoped_lock(cbMtx);
}

void MqttAsyncClient::destroyClient()
{
    // Paho reports all unfinished messages as failed. Without free places no waiting message is sent for them.
    unfinishedQos2 += MAX_UNFINISHED_QOS2;
    MQTTAsync_destroy(&client);

    auto lock = std::scoped_lock(waitingQos2Mtx);
    waitingQos2.clear();
    unfinishedQos2 = 0;
}

void MqttAsyncClient::setUsernamePasswrod(std::string username, std::string password)
{
    this->username = username;
    this->password = password;

    connOpts.username = !this->username.empty() ? this->username.c_str() : NULL;
    connOpts.password = !this->password.empty() ? this->password.c_str() : NULL;
}

MqttAsyncClient::CmdResultWithToken MqttAsyncClient::publish(const std::string& topic, void* data, size_t dataLen, int qos, bool retained)
{
    std::string tmpErr;
    if (client == nullptr)
    {
        return CmdResultWithToken(false, "MQTTAsync is nullptr");
    }

    if (topic.empty())
    {
        return CmdResultWithToken(false, "topic is empty");
    }

    if (qos > 2 || qos < 0)
    {
        return CmdResultWithToken(false, "QoS is wrong");
    }

    if (qos == 2)
    {
        auto lock = std::scoped_lock(waitingQos2Mtx);
        if (unfinishedQos2 >= MAX_UNFINISHED_QOS2 || !waitingQos2.empty())
        {
            if (waitingQos2.size() >= static_cast<size_t>(createOpts.maxBufferedMessages))
                return CmdResultWithToken(false, MQTTAsync_strerror(MQTTASYNC_MAX_BUFFERED_MESSAGES));
            const auto bytes = static_cast<const uint8_t*>(data);
            waitingQos2.emplace_back(topic, std::vector<uint8_t>(bytes, bytes + dataLen), qos, retained);
            return CmdResultWithToken(true);
        }
        ++unfinishedQos2;
    }

    int token = 0;
    const int rc = send(topic, data, dataLen, qos, retained, token);
    if (qos == 2 && rc != MQTTASYNC_SUCCESS)
    {
        --unfinishedQos2;
        sendWaitingQos2();
    }
    return CmdResultWithToken(rc == MQTTASYNC_SUCCESS, MQTTAsync_strerror(rc), token);
}

int MqttAsyncClient::send(const std::string& topic, const void* data, size_t dataLen, int qos, bool retained, int& token)
{
    MQTTAsync_responseOptions opts = MQTTAsync_responseOptions_initializer;
    MQTTAsync_message pubmsg = MQTTAsync_message_initializer;
    opts.onSuccess = (qos == 2) ? &MqttAsyncClient::onQos2SendSuccess : &MqttAsyncClient::onSendSuccess;
    opts.onFailure = (qos == 2) ? &MqttAsyncClient::onQos2SendFailure : &MqttAsyncClient::onSendFailure;
    opts.context = this;
    pubmsg.payload = const_cast<void*>(data);
    pubmsg.payloadlen = (int)dataLen;
    pubmsg.qos = qos;
    pubmsg.retained = retained ? 1 : 0;
    const int rc = MQTTAsync_sendMessage(client, topic.c_str(), &pubmsg, &opts);
    token = opts.token;
    return rc;
}

bool MqttAsyncClient::hasUnfinishedQos2()
{
    auto lock = std::scoped_lock(waitingQos2Mtx);
    return unfinishedQos2 > 0 || !waitingQos2.empty();
}

void MqttAsyncClient::sendWaitingQos2()
{
    // Only one thread sends at a time to keep the order. It looks for free places once more for every call of another thread.
    if (sendWaitingQos2Calls++ > 0)
        return;

    do
    {
        auto lock = std::unique_lock(waitingQos2Mtx);
        while (!waitingQos2.empty() && unfinishedQos2 < MAX_UNFINISHED_QOS2)
        {
            const auto& message = waitingQos2.front();
            ++unfinishedQos2;
            // Paho's lock is held in callbacks. Waiting for it with this lock held would cause a deadlock.
            lock.unlock();
            int token = 0;
            const int rc = send(
                message.getTopic(), message.getData().data(), message.getData().size(), message.getQos(), message.getRetained(), token);
            lock.lock();

            if (rc != MQTTASYNC_SUCCESS)
                --unfinishedQos2;
            // Other errors end with the reconnection or with the next sent message. Both cause a new call.
            if (rc != MQTTASYNC_SUCCESS && rc != MQTTASYNC_BAD_UTF8_STRING)
                break;
            waitingQos2.pop_front();
        }
    } while (--sendWaitingQos2Calls > 0);
}

MqttAsyncClient::CmdResultWithToken MqttAsyncClient::subscribe(std::string topic, int qos)
{
    MQTTAsync_responseOptions opts = MQTTAsync_responseOptions_initializer;
    opts.onSuccess = MqttAsyncClient::onSubscribeSuccess;
    opts.onFailure = MqttAsyncClient::onSubscribeFailure;
    opts.context = this;
    int rc = MQTTAsync_subscribe(client, topic.c_str(), qos, &opts);
    return CmdResultWithToken(rc == MQTTASYNC_SUCCESS, MQTTAsync_strerror(rc), opts.token);
}

MqttAsyncClient::CmdResultWithToken MqttAsyncClient::unsubscribe(std::string topic)
{
    MQTTAsync_responseOptions opts = MQTTAsync_responseOptions_initializer;
    opts.onSuccess = (MQTTAsync_onSuccess*)&MqttAsyncClient::onUnsubscribeSuccess;
    opts.onFailure = (MQTTAsync_onFailure*)&MqttAsyncClient::onUnsubscribeFailure;
    opts.context = this;
    int rc = MQTTAsync_unsubscribe(client, topic.c_str(), &opts);
    return CmdResultWithToken(rc == MQTTASYNC_SUCCESS, MQTTAsync_strerror(rc), opts.token);
}

MqttAsyncClient::CmdResultWithToken MqttAsyncClient::unsubscribe(const std::vector<std::string>& topics)
{
    MQTTAsync_responseOptions opts = MQTTAsync_responseOptions_initializer;
    opts.onSuccess = (MQTTAsync_onSuccess*)&MqttAsyncClient::onUnsubscribeSuccess;
    opts.onFailure = (MQTTAsync_onFailure*)&MqttAsyncClient::onUnsubscribeFailure;
    opts.context = this;

    std::vector<const char*> topicArray;
    topicArray.reserve(topics.size());

    for (const auto& topic : topics)
    {
        topicArray.push_back(topic.c_str());
    }

    int rc = MQTTAsync_unsubscribeMany(
        client,
        static_cast<int>(topicArray.size()),
        const_cast<char* const*>(topicArray.data()),
        &opts
    );

    return CmdResultWithToken(rc == MQTTASYNC_SUCCESS,
                     MQTTAsync_strerror(rc),
                     opts.token);
}

MqttAsyncClient::CmdResultWithToken MqttAsyncClient::waitForCompletion(int token, unsigned long toutMs)
{
    int rc = MQTTAsync_waitForCompletion(client, token, toutMs);
    return CmdResultWithToken(rc == MQTTASYNC_SUCCESS, MQTTAsync_strerror(rc));
}

void MqttAsyncClient::setServerURL(std::string serverUrl)
{
    if (serverUrl != "")
    {
        serverUrl = "tcp://" + serverUrl;
    }
    this->serverUrl = serverUrl;
}

void MqttAsyncClient::setClientId(std::string clientId)
{
    this->clientId = clientId;
}

std::string MqttAsyncClient::getServerUrl() const
{
    return serverUrl;
}

void MqttAsyncClient::onDeliveryCompleted(void* context, MQTTAsync_token token)
{
    if (context != nullptr)
    {
        auto clienttInst = (MqttAsyncClient*)context;
        auto lock = clienttInst->getCbLock();
        if (clienttInst->onDeliveryCompletedCb)
            clienttInst->onDeliveryCompletedCb(token);
    }
}

void MqttAsyncClient::onConnected(void* context, char* /*cause*/)
{
    if (context != nullptr)
    {
        auto clienttInst = (MqttAsyncClient*)context;
        clienttInst->pendingConnect = false;
        clienttInst->sendWaitingQos2();
        auto lock = clienttInst->getCbLock();
        if (clienttInst->onConnectedCb)
            clienttInst->onConnectedCb(MQTTASYNC_SUCCESS, "");
    }
}

void MqttAsyncClient::onConnectionLost(void* context, char* cause)
{
    std::string msg((cause) ? cause : "");
    // Reconnect procedure here!
    if (context != nullptr)
    {
        auto clienttInst = (MqttAsyncClient*)context;
        clienttInst->pendingConnect = false;
        auto lock = clienttInst->getCbLock();
        if (clienttInst->onConnectionLostCb)
            clienttInst->onConnectionLostCb(msg);
    }
}

int MqttAsyncClient::onMsgArrived(void* context, char* topicName, int /*topicLen*/, MQTTAsync_message* message)
{
    if (context != nullptr && message != nullptr)
    {
        MqttAsyncClient* client = (MqttAsyncClient*)context;
        {
            auto lock = client->getCbLock();
            auto it = (topicName != nullptr) ? client->onMsgArrivedCbs.find(topicName) : client->onMsgArrivedCbs.end();
            if (client->onMsgArrivedCmnCb || it != client->onMsgArrivedCbs.end())
            {
                mqtt::MqttMessage msg;
                msg.setTopic(topicName);
                msg.addData((uint8_t*)message->payload, message->payloadlen);
                msg.setQos(message->qos);
                msg.setRetained(message->retained != 0);
                if (client->onMsgArrivedCmnCb)
                    client->onMsgArrivedCmnCb(*client, msg);
                if (it != client->onMsgArrivedCbs.end() && it->second)
                    it->second(*client, msg);
            }
        }
    }
    if (message != nullptr)
        MQTTAsync_freeMessage(&message);
    MQTTAsync_free(topicName);
    return 1;
}

void MqttAsyncClient::onSendSuccess(void* context, MQTTAsync_successData* data)
{
    if (context != nullptr && data != nullptr)
    {
        auto clienttInst = (MqttAsyncClient*)context;
        clienttInst->sendWaitingQos2();
        auto lock = clienttInst->getCbLock();
        if (clienttInst->onSentCb)
            clienttInst->onSentCb(data->token, true);
    }
}

void MqttAsyncClient::onSendFailure(void* context, MQTTAsync_failureData* data)
{
    if (context != nullptr && data != nullptr)
    {
        auto clienttInst = (MqttAsyncClient*)context;
        clienttInst->sendWaitingQos2();
        auto lock = clienttInst->getCbLock();
        if (clienttInst->onSentCb)
            clienttInst->onSentCb(data->token, false);
    }
}

void MqttAsyncClient::onQos2SendSuccess(void* context, MQTTAsync_successData* data)
{
    --((MqttAsyncClient*)context)->unfinishedQos2;
    onSendSuccess(context, data);
}

void MqttAsyncClient::onQos2SendFailure(void* context, MQTTAsync_failureData* data)
{
    --((MqttAsyncClient*)context)->unfinishedQos2;
    onSendFailure(context, data);
}

void MqttAsyncClient::onConnectSuccess(void* context, MQTTAsync_successData* /*data*/)
{
    // TODO : check when this is called
    if (context != nullptr)
    {
        auto clienttInst = (MqttAsyncClient*)context;
        clienttInst->pendingConnect = false;
    }
}

void MqttAsyncClient::onConnectFailure(void* context, MQTTAsync_failureData* data)
{
    if (context != nullptr)
    {
        auto clienttInst = (MqttAsyncClient*)context;
        clienttInst->pendingConnect = false;
        auto lock = clienttInst->getCbLock();
        if (clienttInst->onConnectedCb)
        {
            const int code = data != nullptr ? data->code : MQTTASYNC_FAILURE;
            const std::string message = (data != nullptr && data->message != nullptr) ? data->message : "";
            clienttInst->onConnectedCb(code, message);
        }
    }
}

void MqttAsyncClient::onDisconnectSuccess(void* context, MQTTAsync_successData* /*data*/)
{
    // TODO : check when this is called
    if (context != nullptr)
    {
        auto clienttInst = (MqttAsyncClient*)context;
        auto lock = clienttInst->getCbLock();
        if (clienttInst->onInternalDisconnectCb)
            clienttInst->onInternalDisconnectCb(true);
        if (clienttInst->onDisconnectCb)
            clienttInst->onDisconnectCb(true);
    }
}

void MqttAsyncClient::onDisconnectFailure(void* context, MQTTAsync_failureData* /*data*/)
{
    // TODO : check when this is called
    if (context != nullptr)
    {
        auto clienttInst = (MqttAsyncClient*)context;
        auto lock = clienttInst->getCbLock();
        if (clienttInst->onInternalDisconnectCb)
            clienttInst->onInternalDisconnectCb(false);
        if (clienttInst->onDisconnectCb)
            clienttInst->onDisconnectCb(false);
    }
}

void MqttAsyncClient::onSubscribeSuccess(void* /*context*/, MQTTAsync_successData* /*response*/)
{
}

void MqttAsyncClient::onSubscribeFailure(void* /*context*/, MQTTAsync_failureData* /*response*/)
{
}

void MqttAsyncClient::onUnsubscribeSuccess(void* context, MQTTAsync_successData* response)
{
    if (context != nullptr)
    {
        auto clienttInst = (MqttAsyncClient*)context;
        auto lock = clienttInst->getCbLock();
        if (clienttInst->onUnsubscribeCb)
            clienttInst->onUnsubscribeCb(response->token, true);
    }
}

void MqttAsyncClient::onUnsubscribeFailure(void* context, MQTTAsync_failureData* response)
{
    if (context != nullptr)
    {
        auto clienttInst = (MqttAsyncClient*)context;
        auto lock = clienttInst->getCbLock();
        if (clienttInst->onUnsubscribeCb)
            clienttInst->onUnsubscribeCb(response->token, false);
    }
}

void MqttAsyncClient::setConnectedCb(std::function<void(int, std::string)> cb)
{
    auto lock = getCbLock();
    onConnectedCb = cb;
}

std::string MqttAsyncClient::connectFailureCodeToString(int code)
{
    // MQTT 3.1.1 CONNACK return codes - Paho has no text for them (MQTTAsync_strerror gives "Unknown error code N")
    switch (code)
    {
        case 1:
            return "unacceptable protocol version";
        case 2:
            return "client identifier rejected";
        case 3:
            return "server unavailable";
        case 4:
            return "bad user name or password";
        case 5:
            return "not authorized";
        default:
            // Paho client error codes (MQTTASYNC_*)
            return MQTTAsync_strerror(code);
    }
}

bool MqttAsyncClient::isAuthenticationRejected(int code)
{
    constexpr int BadUserNameOrPassword = 4;
    constexpr int NotAuthorized = 5;
    return code == BadUserNameOrPassword || code == NotAuthorized;
}

void MqttAsyncClient::setMessageArrivedCb(std::string topic, std::function<MsgArrivedCb_type> cb)
{
    auto lock = getCbLock();
    if (!cb)
        onMsgArrivedCbs.erase(topic);
    else
        onMsgArrivedCbs.insert({topic, cb});
}

void MqttAsyncClient::setMessageArrivedCb(std::vector<std::string> topics, std::function<MsgArrivedCb_type> cb)
{
    auto lock = getCbLock();
    for (const auto& topic : topics)
    {
        if (!cb)
            onMsgArrivedCbs.erase(topic);
        else
            onMsgArrivedCbs.insert({topic, cb});
    }
}

void MqttAsyncClient::setMessageArrivedCb(std::function<MsgArrivedCb_type> cb)
{
    auto lock = getCbLock();
    onMsgArrivedCmnCb = cb;
}

void MqttAsyncClient::setDisconnectCb(std::function<void(bool)> cb)
{
    auto lock = getCbLock();
    onDisconnectCb = cb;
}

void MqttAsyncClient::setConnectionLostCb(std::function<void(std::string)> cb)
{
    auto lock = getCbLock();
    onConnectionLostCb = cb;
}

void MqttAsyncClient::setSentCb(std::function<void(int, bool)> cb)
{
    auto lock = getCbLock();
    onSentCb = cb;
}

void MqttAsyncClient::setUnsubscribeCb(std::function<void(int, bool)> cb)
{
    auto lock = getCbLock();
    onUnsubscribeCb = cb;
}

void MqttAsyncClient::setDeliveryCompletedCb(std::function<void(int)> cb)
{
    auto lock = getCbLock();
    onDeliveryCompletedCb = cb;
}
} // namespace mqtt
