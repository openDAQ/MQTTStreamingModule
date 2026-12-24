#include "mqtt_streaming_module/constants.h"
#include "mqtt_streaming_protocol/JsonConfigWrapper.h"
#include "mqtt_streaming_protocol/utils.h"
#include <boost/algorithm/string.hpp>
#include <fstream>
#include <mqtt_streaming_module/helper.h>
#include <mqtt_streaming_module/mqtt_json_decoder_fb_impl.h>
#include <mqtt_streaming_module/mqtt_subscriber_fb_impl.h>
#include <mqtt_streaming_module/property_helper.h>
#include <opendaq/binary_data_packet_factory.h>
#include <sstream>
#include <chrono>

BEGIN_NAMESPACE_OPENDAQ_MQTT_STREAMING_MODULE

constexpr int MQTT_FB_UNSUBSCRIBE_TOUT = 3000;

std::atomic<int> MqttSubscriberFbImpl::localIndex = 0;

MqttSubscriberFbImpl::MqttSubscriberFbImpl(const ContextPtr& ctx,
                                           const ComponentPtr& parent,
                                           const FunctionBlockTypePtr& type,
                                           std::shared_ptr<mqtt::MqttAsyncClient> subscriber,
                                           const PropertyObjectPtr& config)
    : FunctionBlock(type, ctx, parent, generateLocalId()),
      subscriber(subscriber),
      topicForSubscribing(""),
      qos(DEFAULT_SUB_QOS),
      enablePreview(false),
      previewDomainMode(DomainSignalMode::None),
      previewIsString(false),
      dataIntervalMs(DEFAULT_SUB_DATA_TIMEOUT),
      lastTsValue(0),
      nestedFbTypes(nullptr),
      statuses(std::make_shared<utils::StatusContainer>())
{
    initComponentStatus();
    initStatusContainer();
    initNestedFbTypes();
    if (config.assigned())
        initProperties(populateDefaultConfig(type.createDefaultConfig(), config));
    else
        initProperties(type.createDefaultConfig());
    if (topicForSubscribing.empty())
    {
        readJsonConfig();
    }
    else
    {
        LOG_W("\'{}\' property is set. JSON configuration (\'{}\' and \'{}\') will be ignored.",
              PROPERTY_NAME_SUB_TOPIC,
              PROPERTY_NAME_SUB_JSON_CONFIG,
              PROPERTY_NAME_SUB_JSON_CONFIG_FILE);
    }
    createSignals();
    subscribeToTopic();

    startProcessingThread();

    updateStatuses();
}

MqttSubscriberFbImpl::~MqttSubscriberFbImpl()
{
    stopProcessingThread();
    unsubscribeFromTopic();
}

void MqttSubscriberFbImpl::removed()
{
    stopProcessingThread();
    unsubscribeFromTopic();
    {
        auto lockProcessing = std::scoped_lock(processingMutex);
        nestedFunctionBlocks.clear();
    }
    FunctionBlock::removed();
}

void MqttSubscriberFbImpl::startProcessingThread()
{
    processingRunning = true;
    processingThread = std::thread([this] { processingLoop(); });
}

void MqttSubscriberFbImpl::stopProcessingThread()
{
    {
        std::scoped_lock lock(queueMutex);
        processingRunning = false;
    }
    queueCv.notify_all();
    if (processingThread.joinable())
        processingThread.join();
}

void MqttSubscriberFbImpl::initStatusContainer()
{
    configErr = statuses->addStatus("Config");
    jsonConfigErr = statuses->addStatus("JSON config");
    domainValueErr = statuses->addStatus("Domain signal value");
    subscriptionErr = statuses->addStatus("Subscription");
    dataAcqStatus = statuses->addStatus("Data acquisition");
}

void MqttSubscriberFbImpl::updateStatuses()
{
    if (!statuses->isUpdated())
        return;

    std::scoped_lock lock(componentStatusMutex);

    if (!jsonConfigErr.ok())
    {
        setComponentStatusWithMessage(ComponentStatus::Error, jsonConfigErr.buildStatusMessage());
    }
    else if (!configErr.ok())
    {
        setComponentStatusWithMessage(ComponentStatus::Error, configErr.buildStatusMessage());
    }
    else if (!subscriptionErr.ok())
    {
        setComponentStatusWithMessage(ComponentStatus::Error, subscriptionErr.buildStatusMessage());
    }
    else if (!dataAcqStatus.ok())
    {
        setComponentStatusWithMessage(ComponentStatus::Warning, dataAcqStatus.rawStatusMessage());
    }
    else if (!domainValueErr.ok())
    {
        setComponentStatusWithMessage(ComponentStatus::Warning, domainValueErr.buildStatusMessage());
    }
    else
    {
        setComponentStatusWithMessage(ComponentStatus::Ok, "Data has been received");
    }
}

void MqttSubscriberFbImpl::onSignalsMessage(const mqtt::MqttAsyncClient&, const mqtt::MqttMessage& msg)
{
    processMessage(msg);
}

void MqttSubscriberFbImpl::initProperties(const PropertyObjectPtr& config)
{
    for (const auto& prop : config.getAllProperties())
    {
        const auto propName = prop.getName();
        if (propName == PROPERTY_NAME_SUB_JSON_CONFIG || propName == PROPERTY_NAME_SUB_JSON_CONFIG_FILE)
        {
            if (!objPtr.hasProperty(propName))
            {
                auto propClone = PropertyBuilder(prop.getName())
                                     .setValueType(prop.getValueType())
                                     .setDescription(prop.getDescription())
                                     .setDefaultValue(prop.getValue())
                                     .setVisible(false)
                                     .setReadOnly(true)
                                     .build();
                objPtr.addProperty(propClone);
            }
        }
        else
        {
            if (!objPtr.hasProperty(propName))
            {
                if (const auto internalProp = prop.asPtrOrNull<IPropertyInternal>(true); internalProp.assigned())
                {
                    objPtr.addProperty(internalProp.clone());
                    objPtr.setPropertyValue(propName, prop.getValue());
                    objPtr.getOnPropertyValueWrite(prop.getName()) += [this](PropertyObjectPtr&, PropertyValueEventArgsPtr&)
                    { propertyChanged(); };
                }
            }
            else
            {
                objPtr.setPropertyValue(propName, prop.getValue());
            }
        }
    }
    readProperties();
}

FunctionBlockTypePtr MqttSubscriberFbImpl::CreateType()
{
    auto defaultConfig = PropertyObject();
    {
        auto builder =
            StringPropertyBuilder(PROPERTY_NAME_SUB_TOPIC, String("")).setDescription("An MQTT topic to subscribe to for receiving data.");
        defaultConfig.addProperty(builder.build());
    }
    {
        auto builder =
            SelectionPropertyBuilder(PROPERTY_NAME_SUB_QOS, List<IInteger>(0, 1, 2), DEFAULT_SUB_QOS)
                .setDescription(
                    fmt::format("MQTT Quality of Service level for subscribing. It can be 0 (at most once), 1 (at least once), or 2 "
                                "(exactly once). By default it is set to {}.",
                                DEFAULT_SUB_QOS));
        defaultConfig.addProperty(builder.build());
    }
    {
        auto builder = BoolPropertyBuilder(PROPERTY_NAME_SUB_PREVIEW_SIGNAL, False)
            .setDescription("Enables previewing of the subscribed signal data in the function block's output signal. "
                            "By default it is set to false.");
        defaultConfig.addProperty(builder.build());
    }
    {
        auto builder =
            SelectionPropertyBuilder(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_TS_MODE,
                                     List<IString>("None", "System time"),
                                     static_cast<int>(DomainSignalMode::None))
                .setVisible(EvalValue(std::string("$") + PROPERTY_NAME_SUB_PREVIEW_SIGNAL))
                .setDescription(
                    "Defines the domain of the preview signal. By default it is set to None, which means that the preview signal doesn't "
                    "have a timestamp. If set to System time, the preview signal's timestamp is set to the system time when the MQTT "
                    "message is received.");
        defaultConfig.addProperty(builder.build());
    }
    {
        auto builder = BoolPropertyBuilder(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_IS_STRING, False)
                           .setVisible(EvalValue(std::string("$") + PROPERTY_NAME_SUB_PREVIEW_SIGNAL))
                           .setDescription("Specifies whether the preview signal data type is string. "
                                           "By default it is set to false.");
        defaultConfig.addProperty(builder.build());
    }
    {
        auto builder =
            IntPropertyBuilder(PROPERTY_NAME_SUB_DATA_TIMEOUT, DEFAULT_SUB_DATA_TIMEOUT)
                .setDescription(fmt::format("If no MQTT message is received within this interval (ms), the data acquisition status is set. "
                                            "Set to 0 to disable the check. By default {} ms.",
                                            DEFAULT_SUB_DATA_TIMEOUT));
        defaultConfig.addProperty(builder.build());
    }
    {
        auto builder =
            StringPropertyBuilder(PROPERTY_NAME_SUB_JSON_CONFIG, String(""))
                .setDescription("JSON configuration string that defines an MQTT topic and corresponding signals to subscribe to.");
        defaultConfig.addProperty(builder.build());
    }
    {
        auto builder = StringPropertyBuilder(PROPERTY_NAME_SUB_JSON_CONFIG_FILE, String(""))
                           .setDescription("Path to file where the JSON configuration string is stored.");
        defaultConfig.addProperty(builder.build());
    }

    const auto fbType =
        FunctionBlockType(SUB_FB_NAME,
                          SUB_FB_NAME,
                          "The subscriber MQTT function block allows subscribing to an MQTT topic and converting MQTT payloads into "
                          "openDAQ signal binary data samples.",
                          defaultConfig);
    return fbType;
}

std::string MqttSubscriberFbImpl::generateLocalId()
{
    return std::string(MQTT_LOCAL_SUB_FB_ID_PREFIX + std::to_string(localIndex++));
}

void MqttSubscriberFbImpl::initNestedFbTypes()
{
    nestedFbTypes = Dict<IString, IFunctionBlockType>();
    // Add a function block type for manual JSON configuration
    {
        const auto fbType = MqttJsonDecoderFbImpl::CreateType();
        nestedFbTypes.set(fbType.getId(), fbType);
    }
}

void MqttSubscriberFbImpl::readProperties()
{
    using namespace property_helper;

    qos = readProperty<int, IInteger>(objPtr, PROPERTY_NAME_SUB_QOS, DEFAULT_SUB_QOS);
    enablePreview = readProperty<bool, IBoolean>(objPtr, PROPERTY_NAME_SUB_PREVIEW_SIGNAL, false);
    previewIsString = readProperty<bool, IBoolean>(objPtr, PROPERTY_NAME_SUB_PREVIEW_SIGNAL_IS_STRING, false);
    auto tmpPreviewDomain =
        readProperty<int, IInteger>(objPtr, PROPERTY_NAME_SUB_PREVIEW_SIGNAL_TS_MODE, static_cast<int>(DomainSignalMode::None));
    if (tmpPreviewDomain < static_cast<int>(DomainSignalMode::_count) && tmpPreviewDomain >= 0)
    {
        previewDomainMode = static_cast<DomainSignalMode>(tmpPreviewDomain);
    }
    else
    {
        previewDomainMode = DomainSignalMode::None;
    }

    dataIntervalMs = readProperty<uint32_t, IInteger>(objPtr, PROPERTY_NAME_SUB_DATA_TIMEOUT, DEFAULT_SUB_DATA_TIMEOUT);

    const std::string topic = readProperty<std::string, IString>(objPtr, PROPERTY_NAME_SUB_TOPIC, std::string(""));
    const auto result = setTopic(topic);
    if (result.success)
    {
        configErr.reset();
    }
    else
    {
        configErr.set(fmt::format("Invalid topic name ({})", result.msg));
    }
}

void MqttSubscriberFbImpl::readJsonConfig()
{
    bool hasJsonConfig = false;
    if (objPtr.hasProperty(PROPERTY_NAME_SUB_JSON_CONFIG))
    {
        const auto signalConfig = objPtr.getPropertyValue(PROPERTY_NAME_SUB_JSON_CONFIG).asPtrOrNull<IString>();
        if (signalConfig.assigned())
        {
            if (!signalConfig.toStdString().empty())
            {
                hasJsonConfig = true;
                setJsonConfig(signalConfig.toStdString());
            }
        }
    }
    if (hasJsonConfig == false && objPtr.hasProperty(PROPERTY_NAME_SUB_JSON_CONFIG_FILE))
    {
        const auto configPath = objPtr.getPropertyValue(PROPERTY_NAME_SUB_JSON_CONFIG_FILE).asPtrOrNull<IString>();
        if (configPath.assigned())
        {
            if (!configPath.toStdString().empty())
            {
                auto res = readFileToString(configPath.toStdString());
                if (res.first)
                {
                    hasJsonConfig = true;
                    setJsonConfig(res.second);
                }
                else
                {
                    auto msg = fmt::format("Failed to read JSON config from file: {}", configPath.toStdString());
                    LOG_W("{}", msg);
                    jsonConfigErr.set(msg);
                }
            }
        }
    }
}

std::pair<bool, std::string> MqttSubscriberFbImpl::readFileToString(const std::string& filePath)
{
    std::ifstream file(filePath);
    if (!file)
        return std::pair(false, "");

    std::ostringstream buffer;
    buffer << file.rdbuf(); // Read the entire file buffer
    return std::pair(true, buffer.str());
}

void MqttSubscriberFbImpl::setJsonConfig(const std::string config)
{
    mqtt::JsonConfigWrapper jsonConfigWrapper(config);
    auto result = jsonConfigWrapper.isJsonValid();
    if (result.success)
    {
        configErr.reset();
        auto topic = jsonConfigWrapper.extractTopic();
        result = setTopic(topic);
        if (result.success)
        {
            {
                auto event = objPtr.getOnPropertyValueWrite(PROPERTY_NAME_SUB_TOPIC);
                event.mute();
                objPtr.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, String(topic));
                event.unmute();
            }
            if (const auto signalDscs = jsonConfigWrapper.extractDescription(); !signalDscs.empty())
            {
                using DSM = mqtt::MqttDataWrapper::DomainSignalMode;
                auto fbConfig = MqttJsonDecoderFbImpl::CreateType().createDefaultConfig();
                for (const auto& [signalName, descriptor] : signalDscs)
                {
                    LOG_I("Creating a decoder FB for the signal \"{}\":", signalName);
                    fbConfig.setPropertyValue(PROPERTY_NAME_DEC_VALUE_NAME, descriptor.valueFieldName);

                    if (const auto valueType = mqtt::MqttDataWrapper::valueTypeFromName(descriptor.valueType))
                        fbConfig.setPropertyValue(PROPERTY_NAME_DEC_VALUE_TYPE, static_cast<int>(*valueType));
                    else
                        fbConfig.clearPropertyValue(PROPERTY_NAME_DEC_VALUE_TYPE);

                    const auto tsMode = descriptor.tsFieldName.empty() ? DSM::None : DSM::ExtractFromMessage;
                    fbConfig.setPropertyValue(PROPERTY_NAME_DEC_TS_MODE, static_cast<int>(tsMode));
                    fbConfig.setPropertyValue(PROPERTY_NAME_DEC_TS_NAME, descriptor.tsFieldName);
                    if (descriptor.unit.assigned())
                        fbConfig.setPropertyValue(PROPERTY_NAME_DEC_UNIT, descriptor.unit.getSymbol());
                    else
                        fbConfig.setPropertyValue(PROPERTY_NAME_DEC_UNIT, String(""));
                    MqttSubscriberFbImpl::onAddFunctionBlock(JSON_DECODER_FB_NAME, fbConfig);
                }
            }
        }
    }
    if (!result.success)
    {
        result.msg = fmt::format("JSON config is wrong! {}", result.msg);
        LOG_W("{}", result.msg);
        jsonConfigErr.set(result.msg);
    }
}

void MqttSubscriberFbImpl::propertyChanged()
{
    jsonConfigErr.reset();
    domainValueErr.reset();

    auto lockProcessing = std::scoped_lock(processingMutex);
    auto result = unsubscribeFromTopic();
    if (result.success)
    {
        readProperties();
        reconfigureSignal();
        subscribeToTopic();
    }
    else
    {
        LOG_W("Failed to unsubscribe from the previous topic before subscribing to a new one; reason: {}", result.msg);
    }
    updateStatuses();

    {
        std::scoped_lock lock(queueMutex);
        forceProcessing = true;
    }
    queueCv.notify_one();
}

mqtt::CmdResult MqttSubscriberFbImpl::setTopic(std::string topic)
{
    const auto validationStatus = mqtt::utils::validateTopic(topic);
    auto lockProcessing = std::scoped_lock(processingMutex);
    if (validationStatus.success)
    {
        LOG_I("An MQTT topic: {}", topic);
        topicForSubscribing = std::move(topic);
    }
    else
    {
        topicForSubscribing.clear();
    }
    return validationStatus;
}

DictPtr<IString, IFunctionBlockType> MqttSubscriberFbImpl::onGetAvailableFunctionBlockTypes()
{
    return nestedFbTypes;
}

FunctionBlockPtr MqttSubscriberFbImpl::onAddFunctionBlock(const StringPtr& typeId, const PropertyObjectPtr& config)
{

    FunctionBlockPtr nestedFunctionBlock;
    if (nestedFbTypes.hasKey(typeId))
    {
        auto fbTypePtr = nestedFbTypes.getOrDefault(typeId);
        if (fbTypePtr.getName() == JSON_DECODER_FB_NAME)
        {
            nestedFunctionBlock =
                createWithImplementation<IFunctionBlock, MqttJsonDecoderFbImpl>(context, functionBlocks, fbTypePtr, config);
        }
    }
    if (nestedFunctionBlock.assigned())
    {
        {
            auto lock = this->getRecursiveConfigLock2();
            FunctionBlockImpl::addNestedFunctionBlock(nestedFunctionBlock);
        }
        {
            auto lockProcessing = std::scoped_lock(processingMutex);
            nestedFunctionBlocks.push_back(nestedFunctionBlock);
        }
    }
    else
    {
        DAQ_THROW_EXCEPTION(NotFoundException, "Function block type is not available: " + typeId.toStdString());
    }
    return nestedFunctionBlock;
}

void MqttSubscriberFbImpl::onRemoveFunctionBlock(const FunctionBlockPtr& functionBlock)
{
    {
        auto lockProcessing = std::scoped_lock(processingMutex);
        auto it = std::find_if(nestedFunctionBlocks.begin(),
                               nestedFunctionBlocks.end(),
                               [&functionBlock](const FunctionBlockPtr& fb) { return fb.getObject() == functionBlock.getObject(); });

        if (it != nestedFunctionBlocks.end())
        {
            nestedFunctionBlocks.erase(it);
        }
    }
    auto lock = this->getRecursiveConfigLock2();
    FunctionBlockImpl::onRemoveFunctionBlock(functionBlock);
}

void MqttSubscriberFbImpl::processMessage(const mqtt::MqttMessage& msg)
{
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        using namespace std::chrono;
        const uint64_t epochTime = duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
        messageQueue.emplace(msg, epochTime);
    }
    queueCv.notify_one();
}

void MqttSubscriberFbImpl::processMessageImpl(const mqtt::MqttMessage& msg, const uint64_t epochTime)
{
    dataAcqStatus.reset();
    const std::string jsonObjStr(msg.getData().begin(), msg.getData().end());

    if (enablePreview)
    {
        auto domainPacket = createDomainDataPacket(epochTime);
        const auto outputPacket = BinaryDataPacket(domainPacket, outputSignal.getDescriptor(), msg.getData().size());
        memcpy(outputPacket.getData(), msg.getData().data(), msg.getData().size());
        if (outputDomainSignal.assigned() && domainPacket.assigned())
            outputDomainSignal.sendPacket(domainPacket);
        outputSignal.sendPacket(outputPacket);
    }

    for (const auto& fb : nestedFunctionBlocks)
    {
        if (fb.assigned())
        {
            auto decoderFb = reinterpret_cast<MqttJsonDecoderFbImpl*>(*fb);
            decoderFb->processMessage(jsonObjStr, epochTime);
        }
    }
}

void MqttSubscriberFbImpl::processingLoop()
{
    auto check = [this]() { return !messageQueue.empty() || !processingRunning.load() || forceProcessing.load(); };
    while (processingRunning)
    {
        const auto interval = dataIntervalMs.load();
        std::queue<std::pair<mqtt::MqttMessage, uint64_t>> localQueue;
        {
            std::unique_lock<std::mutex> lock(queueMutex);
            if (interval > 0)
                queueCv.wait_for(lock, std::chrono::milliseconds(interval), check);
            else
                queueCv.wait(lock, check);

            if (!processingRunning)
                break;

            forceProcessing = false;
            std::swap(localQueue, messageQueue);
        }

        bool hasRelevantMessage = false;
        if (!localQueue.empty())
        {
            auto lockProcessing = std::scoped_lock(processingMutex);
            while (!localQueue.empty())
            {
                const auto& [msg, epochTime] = localQueue.front();
                if (topicForSubscribing == msg.getTopic())
                {
                    processMessageImpl(msg, epochTime);
                    hasRelevantMessage = true;
                }
                localQueue.pop();
            }
        }

        if (hasRelevantMessage)
            dataAcqStatus.reset();
        else if (interval != 0)
            dataAcqStatus.set("Waiting for data for the topic: " + getSubscribedTopic());
        updateStatuses();
    }
}


DataPacketPtr MqttSubscriberFbImpl::createDomainDataPacket(const uint64_t epochTime)
{
    DataPacketPtr domainPacket;
    if (!outputDomainSignal.assigned())
        return domainPacket;
    if (previewDomainMode == DomainSignalMode::SystemTime)
    {
        domainPacket = daq::DataPacket(outputDomainSignal.getDescriptor(), 1);
        std::memcpy(domainPacket.getRawData(), &epochTime, sizeof(epochTime));
        if (lastTsValue == epochTime)
        {
            domainValueErr.set("Domain signal value for one of the received messages is the same as previous. "
                               "Data may be lost!");
        }
        lastTsValue = epochTime;
    }
    return  domainPacket;
}

void MqttSubscriberFbImpl::createSignals()
{
    if (enablePreview)
    {
        const auto signalDsc = DataDescriptorBuilder().setSampleType(previewIsString ? SampleType::String : SampleType::Binary).build();
        outputSignal = createAndAddSignal(DEFAULT_VALUE_SIGNAL_LOCAL_ID, signalDsc);
        if (previewDomainMode != DomainSignalMode::None)
        {
            outputSignal.setDomainSignal(createDomainSignal());
        }
    }
}

SignalConfigPtr MqttSubscriberFbImpl::createDomainSignal()
{
    auto getEpoch = []() -> std::string
    {
        const std::time_t epochTime = std::chrono::system_clock::to_time_t(std::chrono::time_point<std::chrono::system_clock>{});
        char buf[48];
        strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", gmtime(&epochTime));
        return {buf};
    };

    const auto domainSignalDsc = DataDescriptorBuilder()
                                     .setSampleType(SampleType::UInt64)
                                     .setUnit(Unit("s", -1, "seconds", "time"))
                                     .setRule(ExplicitDomainDataRule())
                                     .setTickResolution(Ratio(1, 1'000'000))
                                     .setOrigin(getEpoch())
                                     .setName("Time")
                                     .build();
    outputDomainSignal = createAndAddSignal(DEFAULT_TS_SIGNAL_LOCAL_ID, domainSignalDsc, false);
    return outputDomainSignal;
}

void MqttSubscriberFbImpl::removePreviewSignal()
{
    if (outputSignal.assigned())
    {
        removeDomainSignal();
        removeSignal(outputSignal);
        outputSignal = nullptr;
    }
}

void MqttSubscriberFbImpl::removeDomainSignal()
{
    if (outputSignal.assigned())
        outputSignal.setDomainSignal(nullptr);

    if (outputDomainSignal.assigned())
    {
        removeSignal(outputDomainSignal);
        outputDomainSignal = nullptr;
    }
}

void MqttSubscriberFbImpl::reconfigureSignal()
{
    if (enablePreview)
    {
        if (!outputSignal.assigned())
        {
            createSignals();
        }
        else
        {
            if ((outputSignal.getDescriptor().getSampleType() == SampleType::String) != previewIsString)
            {
                outputSignal.setDescriptor(DataDescriptorBuilderCopy(outputSignal.getDescriptor())
                                               .setSampleType(previewIsString ? SampleType::String : SampleType::Binary)
                                               .build());
            }
            if (previewDomainMode == DomainSignalMode::None)
            {
                removeDomainSignal();
            }
            else if (!outputDomainSignal.assigned())
            {
                createDomainSignal();
                outputSignal.setDomainSignal(outputDomainSignal);
            }
        }
    }
    else
    {
        removePreviewSignal();
    }
}

std::string MqttSubscriberFbImpl::getSubscribedTopic() const
{
    auto lockProcessing = std::scoped_lock(processingMutex);
    return topicForSubscribing;
}

void MqttSubscriberFbImpl::clearSubscribedTopic()
{
    auto lockProcessing = std::scoped_lock(processingMutex);
    topicForSubscribing.clear();
}

mqtt::CmdResult MqttSubscriberFbImpl::subscribeToTopic()
{
    mqtt::CmdResult result{false};
    if (subscriber)
    {
        auto lambda = [this](const mqtt::MqttAsyncClient& client, mqtt::MqttMessage& msg) { this->onSignalsMessage(client, msg); };
        const auto topic = getSubscribedTopic();
        if (!topic.empty())
        {
            LOG_I("Trying to subscribe to the topic : {}", topic);
            subscriber->setMessageArrivedCb(topic, lambda);
            if (auto subRes = subscriber->subscribe(topic, qos); subRes.success == false)
            {
                LOG_W("Failed to subscribe to the topic: \"{}\"; reason: {}", topic, subRes.msg);
                subscriptionErr.set(std::string("Some topics failed to subscribe! The reason: ") + subRes.msg);
                result = {false, "Failed to subscribe to the topic: \"" + topic + "\"; reason: " + subRes.msg};
            }
            else
            {
                // subscriber->subscribe(...) is asynchronous. It puts command in queue and returns immediately.
                LOG_D("Trying to subscribe to the topic: {}", topic);
                dataAcqStatus.set("Waiting for data for the topic: " + topic);
                subscriptionErr.reset();
                result = {true, ""};
            }
        }
        else
        {
            result = {false, "Couldn't subscribe to an empty topic"};
            subscriptionErr.set(result.msg);
            LOG_W("{}", result.msg);
        }
    }
    else
    {
        const std::string msg = "MQTT subscriber client is not set!";
        subscriptionErr.set(msg);
        result = {false, msg};
    }
    return result;
}

mqtt::CmdResult MqttSubscriberFbImpl::unsubscribeFromTopic()
{
    mqtt::CmdResult result{true};
    if (subscriber)
    {
        const auto topic = getSubscribedTopic();
        if (!topic.empty())
        {
            subscriber->setMessageArrivedCb(topic, nullptr);
            mqtt::MqttAsyncClient::CmdResultWithToken unsubRes = subscriber->unsubscribe(topic);
            if (unsubRes.success)
                unsubRes = subscriber->waitForCompletion(unsubRes.token, MQTT_FB_UNSUBSCRIBE_TOUT);

            if (unsubRes.success)
            {
                clearSubscribedTopic();
                LOG_I("The topic \'{}\' has been unsubscribed successfully", topic);
                subscriptionErr.reset();
                result = {true};
            }
            else
            {
                const auto msg = fmt::format("Failed to unsubscribe from the topic \'{}\'; reason: {}", topic, unsubRes.msg);
                LOG_W("{}", msg);
                subscriptionErr.set(msg);
                result = {false, msg};
            }
        }
    }
    else
    {
        const std::string msg = "MQTT subscriber client is not set!";
        subscriptionErr.set(msg);
        result = {false, msg};
    }
    return result;
}

END_NAMESPACE_OPENDAQ_MQTT_STREAMING_MODULE
