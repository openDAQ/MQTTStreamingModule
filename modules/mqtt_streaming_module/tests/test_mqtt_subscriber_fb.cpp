#include "mqtt_streaming_module/mqtt_json_decoder_fb_impl.h"
#include "mqtt_streaming_module/mqtt_subscriber_fb_impl.h"
#include "test_daq_test_helper.h"
#include "test_data.h"
#include <coreobjects/property_factory.h>
#include <coreobjects/property_object_factory.h>
#include <mqtt_streaming_module/constants.h>
#include <opendaq/reader_factory.h>
#include <testutils/testutils.h>
#include "MqttAsyncClientWrapper.h"
#include <mqtt_streaming_helper/timer.h>
#include <ctime>
#ifdef _WIN32
#include <windows.h>
#endif

using namespace daq;
using namespace daq::modules::mqtt_streaming_module;
using SDSM = MqttSubscriberFbImpl::DomainSignalMode;

namespace daq::modules::mqtt_streaming_module
{
class MqttSubscriberFbHelper
{
public:
    std::unique_ptr<MqttSubscriberFbImpl> obj;

    void CreateSubFB(std::string topic,
                     bool enablePreview = true,
                     SDSM previewTsMode = SDSM::None,
                     uint32_t dataInterval = 0)
    {
        const auto fbType = MqttSubscriberFbImpl::CreateType();
        auto config = fbType.createDefaultConfig();
        config.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, topic);
        config.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL, enablePreview ? True : False);
        config.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_TS_MODE, static_cast<int>(previewTsMode));
        config.setPropertyValue(PROPERTY_NAME_SUB_DATA_TIMEOUT, dataInterval);
        obj = std::make_unique<MqttSubscriberFbImpl>(NullContext(), nullptr, fbType, nullptr, config);
    }

    void CreateSubFB(daq::PropertyObjectPtr config)
    {
        const auto fbType = MqttSubscriberFbImpl::CreateType();
        obj = std::make_unique<MqttSubscriberFbImpl>(NullContext(), nullptr, fbType, nullptr, config);
    }

    auto getSignals()
    {
        auto signalList = List<ISignal>();
        obj->getSignals(&signalList);
        return signalList;
    }

    auto getNestedFbs()
    {
        auto fbList = List<IFunctionBlock>();
        obj->getFunctionBlocks(&fbList);
        return fbList;
    }

    std::string buildTopicName(const std::string& postfix = "")
    {
        return std::string("test/topic/") + std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()) + postfix;
    }

    std::string buildClientId()
    {
        return std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()) + "_ClientId";
    }

    void onSignalsMessage(const mqtt::MqttMessage& msg)
    {
        mqtt::MqttAsyncClient unused;
        obj->onSignalsMessage(unused, msg);
    }

    DataPacketPtr createDomainDataPacket(daq::FunctionBlockPtr subFb, const uint64_t epochTime)
    {
        auto fb = reinterpret_cast<MqttSubscriberFbImpl*>(*subFb);
        DataPacketPtr dp = fb->createDomainDataPacket(epochTime);
        fb->dataAcqStatus.reset();
        fb->updateStatuses();
        return dp;
    }

    bool waitStatusTheSame(size_t ms, daq::FunctionBlockPtr fb, EnumerationPtr status) {
        helper::utils::Timer timer(ms);
        auto getComponentStatus = [&fb]() { return fb.getStatusContainer().getStatus("ComponentStatus"); };
        bool result = true;
        while (!timer.expired())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            result = (getComponentStatus() == status);
            if (result == false)
                break;
        }
        return result;
    }

    bool waitStatusChange(size_t ms, daq::FunctionBlockPtr fb, EnumerationPtr status) {
        helper::utils::Timer timer(ms);
        auto getComponentStatus = [&fb]() { return fb.getStatusContainer().getStatus("ComponentStatus"); };
        bool result = false;
        while (!timer.expired())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            result = (getComponentStatus() == status);
            if (result == true)
                break;
        }
        return result;

    }

    // Processor time of all threads of the process
    static int64_t getProcessorTimeMs()
    {
#ifdef _WIN32
        // clock() returns the elapsed time on Windows
        FILETIME creation, exit, kernel, user;
        GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user);
        const auto toMs = [](const FILETIME& time)
        { return static_cast<int64_t>((static_cast<uint64_t>(time.dwHighDateTime) << 32 | time.dwLowDateTime) / 10'000); };
        return toMs(kernel) + toMs(user);
#else
        return static_cast<int64_t>(std::clock()) * 1000 / CLOCKS_PER_SEC;
#endif
    }
};

class MqttSubscriberFbTest : public testing::Test, public DaqTestHelper, public MqttSubscriberFbHelper
{
};

class MqttSubscriberFbSharedTopicTest : public MqttSubscriberFbTest
{
protected:
    using Messages = std::vector<std::string>;

    struct PreviewFb
    {
        daq::FunctionBlockPtr fb;
        daq::PacketReaderPtr reader;
    };

    const std::string topic = buildTopicName();
    const std::string otherTopic = buildTopicName("Other");
    MqttAsyncClientWrapper publisher{"testPublisherId"};

    void SetUp() override
    {
        StartUp();
        ASSERT_TRUE(publisher.connect("127.0.0.1"));
        // The broker sends the retained message of the topic for each new subscription.
        ASSERT_TRUE(publisher.publishMsg(topic, topic, true));
        ASSERT_TRUE(publisher.publishMsg(otherTopic, otherTopic, true));
    }

    void TearDown() override
    {
        EXPECT_TRUE(publisher.removeRetainedTopic(topic));
        EXPECT_TRUE(publisher.removeRetainedTopic(otherTopic));
    }

    PreviewFb addFb()
    {
        const auto fb = AddSubFb();
        fb.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL, True);
        const auto reader = daq::PacketReader(fb.getSignals()[0]);
        fb.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, topic);
        EXPECT_EQ(readUntil(reader, topic), Messages{topic});
        return {fb, reader};
    }

    // Returns the received messages up to `last`. Gives up after the timeout.
    static Messages readUntil(const daq::PacketReaderPtr& reader, const std::string& last, int timeoutMs = 2000)
    {
        Messages messages;
        helper::utils::Timer timer(timeoutMs);
        while ((messages.empty() || messages.back() != last) && !timer.expired())
        {
            const auto packet = reader.read();
            if (!packet.assigned())
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            else if (const auto dataPacket = packet.asPtrOrNull<IDataPacket>(); dataPacket.assigned())
                messages.emplace_back(static_cast<const char*>(dataPacket.getData()), dataPacket.getDataSize());
        }
        return messages;
    }
};

class MqttSubscriberFbReconnectionTest : public MqttSubscriberFbSharedTopicTest
{
protected:
    static constexpr int reconnectionTimeoutMs = 10000;

    bool loseConnection(bool deleteSession)
    {
        if (!MqttAsyncClientWrapper::interruptConnection("127.0.0.1", mqttDevice.getGlobalId(), deleteSession))
            return false;
        const auto getStatus = [this] { return mqttDevice.getConnectionStatusContainer().getStatus("ConfigurationStatus").getValue(); };
        helper::utils::Timer timer(2000);
        while (getStatus() != "Reconnecting" && !timer.expired())
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return getStatus() == "Reconnecting";
    }
};

class MqttSubscriberFbTopicPTest : public ::testing::TestWithParam<std::pair<std::string, bool>>,
                             public DaqTestHelper,
                             public MqttSubscriberFbHelper
{
};

class MqttSubscriberFbConfigPTest : public ::testing::TestWithParam<std::string>,
                             public DaqTestHelper,
                             public MqttSubscriberFbHelper
{
};

class MqttSubscriberFbConfigFilePTest : public ::testing::TestWithParam<std::string>,
                              public DaqTestHelper,
                              public MqttSubscriberFbHelper
{
};
} // namespace daq::modules::mqtt_streaming_module

TEST_F(MqttSubscriberFbTest, DefaultConfig)
{
    daq::PropertyObjectPtr defaultConfig = MqttSubscriberFbImpl::CreateType().createDefaultConfig();

    ASSERT_TRUE(defaultConfig.assigned());

    EXPECT_EQ(defaultConfig.getAllProperties().getCount(), 8u);

    ASSERT_TRUE(defaultConfig.hasProperty(PROPERTY_NAME_SUB_JSON_CONFIG));
    ASSERT_EQ(defaultConfig.getProperty(PROPERTY_NAME_SUB_JSON_CONFIG).getValueType(), CoreType::ctString);
    EXPECT_EQ(defaultConfig.getPropertyValue(PROPERTY_NAME_SUB_JSON_CONFIG).asPtr<IString>().getLength(), 0u);
    EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_SUB_JSON_CONFIG).getVisible());

    ASSERT_TRUE(defaultConfig.hasProperty(PROPERTY_NAME_SUB_JSON_CONFIG_FILE));
    ASSERT_EQ(defaultConfig.getProperty(PROPERTY_NAME_SUB_JSON_CONFIG_FILE).getValueType(), CoreType::ctString);
    EXPECT_EQ(defaultConfig.getPropertyValue(PROPERTY_NAME_SUB_JSON_CONFIG_FILE).asPtr<IString>().getLength(), 0u);
    EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_SUB_JSON_CONFIG_FILE).getVisible());

    ASSERT_TRUE(defaultConfig.hasProperty(PROPERTY_NAME_SUB_TOPIC));
    ASSERT_EQ(defaultConfig.getProperty(PROPERTY_NAME_SUB_TOPIC).getValueType(), CoreType::ctString);
    EXPECT_EQ(defaultConfig.getPropertyValue(PROPERTY_NAME_SUB_TOPIC).asPtr<IString>().getLength(), 0u);
    EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_SUB_TOPIC).getVisible());

    ASSERT_TRUE(defaultConfig.hasProperty(PROPERTY_NAME_SUB_QOS));
    ASSERT_EQ(defaultConfig.getProperty(PROPERTY_NAME_SUB_QOS).getValueType(), CoreType::ctInt);
    EXPECT_EQ(defaultConfig.getPropertyValue(PROPERTY_NAME_SUB_QOS).asPtr<IInteger>().getValue(DEFAULT_SUB_QOS), DEFAULT_SUB_QOS);
    EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_SUB_QOS).getVisible());

    ASSERT_TRUE(defaultConfig.hasProperty(PROPERTY_NAME_SUB_PREVIEW_SIGNAL));
    ASSERT_EQ(defaultConfig.getProperty(PROPERTY_NAME_SUB_PREVIEW_SIGNAL).getValueType(), CoreType::ctBool);
    EXPECT_EQ(defaultConfig.getPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL).asPtr<IBoolean>().getValue(False), False);
    EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_SUB_PREVIEW_SIGNAL).getVisible());

    ASSERT_TRUE(defaultConfig.hasProperty(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_TS_MODE));
    ASSERT_EQ(defaultConfig.getProperty(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_TS_MODE).getValueType(), CoreType::ctInt);
    EXPECT_EQ(defaultConfig.getPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_TS_MODE).asPtr<IInteger>().getValue(0), 0);
    EXPECT_FALSE(defaultConfig.getProperty(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_TS_MODE).getVisible());

    ASSERT_TRUE(defaultConfig.hasProperty(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_IS_STRING));
    ASSERT_EQ(defaultConfig.getProperty(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_IS_STRING).getValueType(), CoreType::ctBool);
    EXPECT_EQ(defaultConfig.getPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_IS_STRING).asPtr<IBoolean>().getValue(False), False);
    EXPECT_FALSE(defaultConfig.getProperty(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_IS_STRING).getVisible());

    ASSERT_TRUE(defaultConfig.hasProperty(PROPERTY_NAME_SUB_DATA_TIMEOUT));
    ASSERT_EQ(defaultConfig.getProperty(PROPERTY_NAME_SUB_DATA_TIMEOUT).getValueType(), CoreType::ctInt);
    EXPECT_EQ(static_cast<uint32_t>(defaultConfig.getPropertyValue(PROPERTY_NAME_SUB_DATA_TIMEOUT).asPtr<IInteger>()),
              DEFAULT_SUB_DATA_TIMEOUT);
    EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_SUB_DATA_TIMEOUT).getVisible());
}

TEST_F(MqttSubscriberFbTest, PropertyVisibility)
{
    daq::PropertyObjectPtr defaultConfig = MqttSubscriberFbImpl::CreateType().createDefaultConfig();

    defaultConfig.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL, True);
    ASSERT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_IS_STRING).getVisible());
    ASSERT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_TS_MODE).getVisible());
    defaultConfig.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL, False);
    ASSERT_FALSE(defaultConfig.getProperty(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_IS_STRING).getVisible());
    ASSERT_FALSE(defaultConfig.getProperty(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_TS_MODE).getVisible());
}

TEST_F(MqttSubscriberFbTest, Config)
{
    StartUp();
    auto config = MqttSubscriberFbImpl::CreateType().createDefaultConfig();
    config.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, buildTopicName());

    daq::FunctionBlockPtr subFb;
    ASSERT_NO_THROW(subFb = mqttDevice.addFunctionBlock(SUB_FB_NAME, config));

    const auto allProperties = subFb.getAllProperties();
    ASSERT_EQ(allProperties.getCount(), config.getAllProperties().getCount());

    for (const auto& pror : config.getAllProperties())
    {
        const auto propName = pror.getName();
        ASSERT_TRUE(subFb.hasProperty(propName));
        ASSERT_EQ(subFb.getPropertyValue(propName), config.getPropertyValue(propName));
    }
}

TEST_F(MqttSubscriberFbTest, CreationWithDefaultConfig)
{
    StartUp();
    daq::FunctionBlockPtr subFb;
    ASSERT_NO_THROW(subFb = mqttDevice.addFunctionBlock(SUB_FB_NAME));
    EXPECT_EQ(subFb.getSignals(daq::search::Any()).getCount(), 0u);
    ASSERT_TRUE(waitStatusChange(1500, subFb, Enumeration("ComponentStatusType", "Error", daqInstance.getContext().getTypeManager())));
}

TEST_F(MqttSubscriberFbTest, CreationWithPartialConfig)
{
    // If FB has only one property, partial config is equivalent to custom config
    StartUp();
    daq::FunctionBlockPtr subFb;
    auto config = PropertyObject();
    config.addProperty(StringProperty(PROPERTY_NAME_SUB_TOPIC, String(buildTopicName())));
    ASSERT_NO_THROW(subFb = mqttDevice.addFunctionBlock(SUB_FB_NAME, config));
    EXPECT_EQ(subFb.getSignals(daq::search::Any()).getCount(), 0u);
    ASSERT_TRUE(waitStatusChange(1500, subFb, Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager())));
}

TEST_F(MqttSubscriberFbTest, CreationWithCustomConfig)
{
    // If FB has only one property, partial config is equivalent to custom config
    StartUp();
    daq::FunctionBlockPtr subFb;
    auto config = mqttDevice.getAvailableFunctionBlockTypes().get(SUB_FB_NAME).createDefaultConfig();
    config.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL, True);
    config.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, buildTopicName());
    config.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_TS_MODE, static_cast<int>(SDSM::SystemTime));
    ASSERT_NO_THROW(subFb = mqttDevice.addFunctionBlock(SUB_FB_NAME, config));
    EXPECT_EQ(subFb.getSignals(daq::search::Any()).getCount(), 2u);
    ASSERT_TRUE(waitStatusChange(1500, subFb, Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager())));
}

TEST_F(MqttSubscriberFbTest, PreviewSignal)
{
    StartUp();
    daq::FunctionBlockPtr subFb;
    auto config = mqttDevice.getAvailableFunctionBlockTypes().get(SUB_FB_NAME).createDefaultConfig();
    config.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL, True);
    config.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_IS_STRING, False);
    config.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, buildTopicName());
    config.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_TS_MODE, static_cast<int>(SDSM::SystemTime));
    ASSERT_NO_THROW(subFb = mqttDevice.addFunctionBlock(SUB_FB_NAME, config));
    ASSERT_EQ(subFb.getSignals().getCount(), 1u);
    EXPECT_EQ(subFb.getSignals()[0].getDescriptor().getSampleType(), daq::SampleType::Binary);
    subFb.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_IS_STRING, True);
    EXPECT_EQ(subFb.getSignals()[0].getDescriptor().getSampleType(), daq::SampleType::String);
}

TEST_F(MqttSubscriberFbTest, DomainForPreviewSignal)
{
    StartUp();
    daq::FunctionBlockPtr subFb;
    auto config = mqttDevice.getAvailableFunctionBlockTypes().get(SUB_FB_NAME).createDefaultConfig();
    config.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL, True);
    config.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_IS_STRING, False);
    config.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, buildTopicName());
    config.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_TS_MODE, static_cast<int>(SDSM::None));
    ASSERT_NO_THROW(subFb = mqttDevice.addFunctionBlock(SUB_FB_NAME, config));
    ASSERT_EQ(subFb.getSignals(daq::search::Any()).getCount(), 1u);
    subFb.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_TS_MODE, static_cast<int>(SDSM::SystemTime));
    ASSERT_EQ(subFb.getSignals(daq::search::Any()).getCount(), 2u);
    ASSERT_TRUE(subFb.getSignals()[0].getDomainSignal().assigned());
    subFb.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_TS_MODE, static_cast<int>(SDSM::None));
    ASSERT_EQ(subFb.getSignals(daq::search::Any()).getCount(), 1u);
    ASSERT_FALSE(subFb.getSignals()[0].getDomainSignal().assigned());
}

TEST_F(MqttSubscriberFbTest, SubscriptionStatusWaitingForData)
{
    StartUp();

    auto config = mqttDevice.getAvailableFunctionBlockTypes().get(SUB_FB_NAME).createDefaultConfig();

    config.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, buildTopicName());
    daq::FunctionBlockPtr subFb;
    ASSERT_NO_THROW(subFb = mqttDevice.addFunctionBlock(SUB_FB_NAME, config));
    ASSERT_TRUE(waitStatusChange(1500, subFb, Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager())));
}

TEST_P(MqttSubscriberFbTopicPTest, CheckSubscriberFbTopic)
{
    auto [topic, result] = GetParam();
    StartUp();

    auto config = mqttDevice.getAvailableFunctionBlockTypes().get(SUB_FB_NAME).createDefaultConfig();

    config.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, topic);
    config.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL, True);
    daq::FunctionBlockPtr fb;
    ASSERT_NO_THROW(fb = mqttDevice.addFunctionBlock(SUB_FB_NAME, config));
    auto signals = fb.getSignals();
    ASSERT_EQ(signals.getCount(), 1);
    const auto expectedComponentStatus = result ? "Warning" : "Error";
    ASSERT_TRUE(waitStatusChange(1500, fb, Enumeration("ComponentStatusType", expectedComponentStatus, daqInstance.getContext().getTypeManager())));
}

INSTANTIATE_TEST_SUITE_P(TopicTest,
                         MqttSubscriberFbTopicPTest,
                         ::testing::Values(std::make_pair("", false),
                                           std::make_pair("goodTopic/test", true),
                                           std::make_pair("/goodTopic/test0", true),
                                           std::make_pair("badTopic/+/test/topic", false),
                                           std::make_pair("badTopic/+/+/topic", false),
                                           std::make_pair("badTopic/#", false)));

TEST_F(MqttSubscriberFbTest, RemovingNestedFunctionBlock)
{
    StartUp();
    daq::FunctionBlockPtr subFb;
    {
        auto config = PropertyObject();
        config.addProperty(StringProperty(PROPERTY_NAME_SUB_TOPIC, String(buildTopicName())));
        ASSERT_NO_THROW(subFb = mqttDevice.addFunctionBlock(SUB_FB_NAME, config));
        ASSERT_EQ(subFb.getStatusContainer().getStatus("ComponentStatus"),
                  Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager()));
    }
    daq::FunctionBlockPtr jsonDecoderFb;
    {
        auto config = PropertyObject();
        config.addProperty(StringProperty(PROPERTY_NAME_DEC_VALUE_NAME, String("temp")));
        ASSERT_NO_THROW(jsonDecoderFb = subFb.addFunctionBlock(JSON_DECODER_FB_NAME, config));
    }
    ASSERT_EQ(subFb.getFunctionBlocks().getCount(), 1u);

    ASSERT_NO_THROW(subFb.removeFunctionBlock(jsonDecoderFb));
    ASSERT_EQ(subFb.getFunctionBlocks().getCount(), 0u);
}

TEST_F(MqttSubscriberFbTest, TwoFbCreation)
{
    StartUp();
    {
        daq::FunctionBlockPtr fb;
        auto config = PropertyObject();
        config.addProperty(StringProperty(PROPERTY_NAME_SUB_TOPIC, buildTopicName("0")));
        ASSERT_NO_THROW(fb = mqttDevice.addFunctionBlock(SUB_FB_NAME, config));
        EXPECT_TRUE(waitStatusChange(1500, fb, Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager())));
    }
    {
        daq::FunctionBlockPtr fb;
        auto config = PropertyObject();
        config.addProperty(StringProperty(PROPERTY_NAME_SUB_TOPIC, buildTopicName("1")));
        ASSERT_NO_THROW(fb = mqttDevice.addFunctionBlock(SUB_FB_NAME, config));
        EXPECT_TRUE(waitStatusChange(1500, fb, Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager())));
    }
    auto fbs = mqttDevice.getFunctionBlocks();
    ASSERT_EQ(fbs.getCount(), 2u);
}

TEST_F(MqttSubscriberFbTest, PropertyChanged)
{
    StartUp();

    daq::FunctionBlockPtr fb;
    auto config = PropertyObject();
    auto topic = buildTopicName("0");
    config.addProperty(StringProperty(PROPERTY_NAME_SUB_TOPIC, topic));
    ASSERT_NO_THROW(fb = mqttDevice.addFunctionBlock(SUB_FB_NAME, config));
    EXPECT_TRUE(waitStatusChange(1500, fb, Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager())));
    auto subFb = reinterpret_cast<MqttSubscriberFbImpl*>(*fb);

    ASSERT_EQ(topic, subFb->getSubscribedTopic());
    topic = buildTopicName("1");
    fb.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, topic);
    ASSERT_EQ(topic, subFb->getSubscribedTopic());
}

TEST_F(MqttSubscriberFbTest, JsonInit0)
{
    StartUp();
    daq::FunctionBlockPtr subFb;
    auto config = mqttDevice.getAvailableFunctionBlockTypes().get(SUB_FB_NAME).createDefaultConfig();
    config.setPropertyValue(PROPERTY_NAME_SUB_JSON_CONFIG, String(VALID_JSON_1_TOPIC_0));
    ASSERT_NO_THROW(subFb = mqttDevice.addFunctionBlock(SUB_FB_NAME, config));
    ASSERT_EQ(subFb.getFunctionBlocks().getCount(), 3u);
    EXPECT_TRUE(waitStatusChange(1500, subFb, Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager())));
    auto lambda = [&](FunctionBlockPtr nestedFb, std::string value, std::string ts, std::string symbol)
    {
        EXPECT_EQ(nestedFb.getSignals()[0].getName().toStdString(), value);
        if (!symbol.empty())
            EXPECT_EQ(nestedFb.getSignals()[0].getDescriptor().getUnit().getSymbol().toStdString(), symbol);
        EXPECT_EQ(nestedFb.getPropertyValue(PROPERTY_NAME_DEC_VALUE_NAME).asPtr<IString>().toStdString(), value);
        EXPECT_EQ(nestedFb.getPropertyValue(PROPERTY_NAME_DEC_TS_NAME).asPtr<IString>().toStdString(), ts);
    };
    EXPECT_EQ(subFb.getPropertyValue(PROPERTY_NAME_SUB_TOPIC).asPtr<IString>().toStdString(), "openDAQ/RefDev0/IO/AI/RefCh0/Sig/AI0");

    lambda(subFb.getFunctionBlocks()[0], "value", "timestamp", "V");
    lambda(subFb.getFunctionBlocks()[1], "value1", "", "");
    lambda(subFb.getFunctionBlocks()[2], "value2", "", "W");

}

TEST_F(MqttSubscriberFbTest, JsonInit1)
{
    StartUp();
    daq::FunctionBlockPtr subFb;
    auto config = mqttDevice.getAvailableFunctionBlockTypes().get(SUB_FB_NAME).createDefaultConfig();
    config.setPropertyValue(PROPERTY_NAME_SUB_JSON_CONFIG, String(VALID_JSON_1_TOPIC_1));
    ASSERT_NO_THROW(subFb = mqttDevice.addFunctionBlock(SUB_FB_NAME, config));
    ASSERT_EQ(subFb.getFunctionBlocks().getCount(), 3u);
    EXPECT_TRUE(waitStatusChange(1500, subFb, Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager())));
    auto lambda = [&](FunctionBlockPtr nestedFb, std::string value, std::string ts, std::string symbol)
    {
        EXPECT_EQ(nestedFb.getSignals()[0].getName().toStdString(), value);
        if (!symbol.empty())
            EXPECT_EQ(nestedFb.getSignals()[0].getDescriptor().getUnit().getSymbol().toStdString(), symbol);
        EXPECT_EQ(nestedFb.getPropertyValue(PROPERTY_NAME_DEC_VALUE_NAME).asPtr<IString>().toStdString(), value);
        EXPECT_EQ(nestedFb.getPropertyValue(PROPERTY_NAME_DEC_TS_NAME).asPtr<IString>().toStdString(), ts);
    };
    EXPECT_EQ(subFb.getPropertyValue(PROPERTY_NAME_SUB_TOPIC).asPtr<IString>().toStdString(), "/mirip/UNet3AC2/sensor/data");

    lambda(subFb.getFunctionBlocks()[0], "temp", "ts", "°C");
    lambda(subFb.getFunctionBlocks()[1], "humi", "ts", "%");
    lambda(subFb.getFunctionBlocks()[2], "tds_value", "ts", "ppm");

}

TEST_P(MqttSubscriberFbConfigPTest, JsonWrongInit)
{
    const auto configJson = GetParam();
    StartUp();
    daq::FunctionBlockPtr subFb;
    auto config = mqttDevice.getAvailableFunctionBlockTypes().get(SUB_FB_NAME).createDefaultConfig();
    config.setPropertyValue(PROPERTY_NAME_SUB_JSON_CONFIG, String(configJson));
    ASSERT_NO_THROW(subFb = mqttDevice.addFunctionBlock(SUB_FB_NAME, config));
    EXPECT_EQ(subFb.getFunctionBlocks().getCount(), 0u);
    ASSERT_TRUE(waitStatusChange(1500, subFb, Enumeration("ComponentStatusType", "Error", daqInstance.getContext().getTypeManager())));
    ASSERT_TRUE(waitStatusTheSame(1500, subFb, Enumeration("ComponentStatusType", "Error", daqInstance.getContext().getTypeManager())));
    EXPECT_EQ(subFb.getPropertyValue(PROPERTY_NAME_SUB_TOPIC).asPtr<IString>().toStdString(), "");
}

INSTANTIATE_TEST_SUITE_P(
    JsonConfigTest,
    MqttSubscriberFbConfigPTest,
    ::testing::Values(
        VALID_JSON_3_TOPIC_2,
        WILDCARD_JSON_0,
        WILDCARD_JSON_1,
        INVALID_JSON_1,
        INVALID_JSON_3));

TEST_P(MqttSubscriberFbConfigFilePTest, JsonInitFromFile)
{
    const auto configJson = GetParam();
    StartUp();
    daq::FunctionBlockPtr subFb;
    auto config = mqttDevice.getAvailableFunctionBlockTypes().get(SUB_FB_NAME).createDefaultConfig();
    config.setPropertyValue(PROPERTY_NAME_SUB_JSON_CONFIG_FILE, String(configJson));
    ASSERT_NO_THROW(subFb = mqttDevice.addFunctionBlock(SUB_FB_NAME, config));
    EXPECT_TRUE(waitStatusChange(1500, subFb, Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager())));
}

INSTANTIATE_TEST_SUITE_P(JsonConfigTest,
                         MqttSubscriberFbConfigFilePTest,
                         ::testing::Values("data/public-example0.json",
                                           "data/public-example1.json",
                                           "data/public-example2.json",
                                           "data/public-example3.json"));

TEST_F(MqttSubscriberFbTest, JsonInitFromFileWithChecking)
{
    StartUp();
    daq::FunctionBlockPtr subFb;
    auto config = mqttDevice.getAvailableFunctionBlockTypes().get(SUB_FB_NAME).createDefaultConfig();
    config.setPropertyValue(PROPERTY_NAME_SUB_JSON_CONFIG_FILE, String("data/public-example0.json"));
    ASSERT_NO_THROW(subFb = mqttDevice.addFunctionBlock(SUB_FB_NAME, config));
    EXPECT_TRUE(waitStatusChange(1500, subFb, Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager())));
    ASSERT_EQ(subFb.getFunctionBlocks().getCount(), 3u);
    auto lambda = [&](FunctionBlockPtr nestedFb, std::string value, std::string ts, std::string symbol)
    {
        EXPECT_EQ(nestedFb.getSignals()[0].getName().toStdString(), value);
        if (!symbol.empty())
            EXPECT_EQ(nestedFb.getSignals()[0].getDescriptor().getUnit().getSymbol().toStdString(), symbol);
        EXPECT_EQ(nestedFb.getPropertyValue(PROPERTY_NAME_DEC_VALUE_NAME).asPtr<IString>().toStdString(), value);
        EXPECT_EQ(nestedFb.getPropertyValue(PROPERTY_NAME_DEC_TS_NAME).asPtr<IString>().toStdString(), ts);
    };
    EXPECT_EQ(subFb.getPropertyValue(PROPERTY_NAME_SUB_TOPIC).asPtr<IString>().toStdString(), "/mirip/UNet3AC2/sensor/data");

    lambda(subFb.getFunctionBlocks()[0], "temp", "ts", "°C");
    lambda(subFb.getFunctionBlocks()[1], "humi", "ts", "%");
    lambda(subFb.getFunctionBlocks()[2], "tds_value", "ts", "ppm");

}

TEST_F(MqttSubscriberFbTest, JsonInitDomainMode)
{
    using DDSM = mqtt::MqttDataWrapper::DomainSignalMode;

    auto config = MqttSubscriberFbImpl::CreateType().createDefaultConfig();
    config.setPropertyValue(PROPERTY_NAME_SUB_JSON_CONFIG, String(VALID_JSON_1_TOPIC_0));
    CreateSubFB(config);

    auto nestedFbs = getNestedFbs();
    ASSERT_EQ(nestedFbs.getCount(), 3u);

    auto lambda = [](FunctionBlockPtr nestedFb, std::string value, std::string ts, DDSM mode)
    {
        EXPECT_EQ(nestedFb.getPropertyValue(PROPERTY_NAME_DEC_VALUE_NAME).asPtr<IString>().toStdString(), value);
        EXPECT_EQ(static_cast<int>(nestedFb.getPropertyValue(PROPERTY_NAME_DEC_TS_MODE).asPtr<IInteger>()), static_cast<int>(mode));
        EXPECT_EQ(nestedFb.getPropertyValue(PROPERTY_NAME_DEC_TS_NAME).asPtr<IString>().toStdString(), ts);
        ASSERT_EQ(nestedFb.getSignals().getCount(), 1u);
        EXPECT_EQ(nestedFb.getSignals()[0].getDomainSignal().assigned(), mode != DDSM::None);
    };

    lambda(nestedFbs[0], "value", "timestamp", DDSM::ExtractFromMessage);
    lambda(nestedFbs[1], "value1", "", DDSM::None);
    lambda(nestedFbs[2], "value2", "", DDSM::None);
}

TEST_F(MqttSubscriberFbTest, JsonInitDomainModeDataTransfer)
{
    auto config = MqttSubscriberFbImpl::CreateType().createDefaultConfig();
    config.setPropertyValue(PROPERTY_NAME_SUB_JSON_CONFIG, String(VALID_JSON_1_TOPIC_0));
    CreateSubFB(config);

    const auto topic = obj->getSubscribedTopic();
    auto nestedFbs = getNestedFbs();
    ASSERT_EQ(nestedFbs.getCount(), 3u);

    auto signal = nestedFbs[0].getSignals()[0];
    ASSERT_TRUE(signal.getDomainSignal().assigned());
    auto reader = daq::PacketReader(signal);

    constexpr uint64_t tsToSend = 1761567115;
    constexpr double valueToSend = 12.5;
    const std::string payload = R"json({"value": 12.5, "timestamp": 1761567115, "value1": 7})json";

    onSignalsMessage({topic, std::vector<uint8_t>(payload.begin(), payload.end()), 1, 0});
    const auto timeout = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);

    std::vector<double> dataToReceive;
    std::vector<uint64_t> tsToReceive;
    while ((!reader.getEmpty() || std::chrono::steady_clock::now() < timeout) && tsToReceive.empty())
    {
        auto packet = reader.read();
        const auto dataPacket = packet.asPtrOrNull<IDataPacket>();
        if (!dataPacket.assigned())
            continue;

        dataToReceive.push_back(*(static_cast<double*>(dataPacket.getRawData())));
        const auto domainPacket = dataPacket.getDomainPacket();
        ASSERT_TRUE(domainPacket.assigned());
        tsToReceive.push_back(*(static_cast<uint64_t*>(domainPacket.getRawData())));
    }

    ASSERT_EQ(dataToReceive.size(), 1u);
    EXPECT_DOUBLE_EQ(dataToReceive[0], valueToSend);
    ASSERT_EQ(tsToReceive.size(), 1u);
    EXPECT_EQ(tsToReceive[0], tsToSend * 1'000'000ull);
}

TEST_F(MqttSubscriberFbTest, JsonInitValueType)
{
    using DVT = mqtt::MqttDataWrapper::ValueType;

    auto config = MqttSubscriberFbImpl::CreateType().createDefaultConfig();
    config.setPropertyValue(PROPERTY_NAME_SUB_JSON_CONFIG, String(VALID_JSON_VALUE_TYPES));
    CreateSubFB(config);

    auto nestedFbs = getNestedFbs();
    ASSERT_EQ(nestedFbs.getCount(), 3u);

    // The signal without the key comes after one with another value type and still gets the default
    const std::vector<std::pair<DVT, SampleType>> expected{{DVT::Auto, SampleType::Undefined},
                                                           {DVT::Float64, SampleType::Float64},
                                                           {DVT::UInt64, SampleType::UInt64}};
    for (size_t i = 0; i < expected.size(); ++i)
    {
        const auto& [valueType, sampleType] = expected[i];
        EXPECT_EQ(static_cast<int>(nestedFbs[i].getPropertyValue(PROPERTY_NAME_DEC_VALUE_TYPE).asPtr<IInteger>()),
                  static_cast<int>(valueType));
        ASSERT_EQ(nestedFbs[i].getSignals().getCount(), 1u);
        EXPECT_EQ(nestedFbs[i].getSignals()[0].getDescriptor().getSampleType(), sampleType);
    }
}

TEST_F(MqttSubscriberFbTest, JsonInitWrongValueType)
{
    for (const auto& json : {INVALID_JSON_VALUE_TYPE_NAME, INVALID_JSON_VALUE_TYPE_NUMBER})
    {
        auto config = MqttSubscriberFbImpl::CreateType().createDefaultConfig();
        config.setPropertyValue(PROPERTY_NAME_SUB_JSON_CONFIG, String(json));
        CreateSubFB(config);

        // The config is checked before any decoder is created
        EXPECT_EQ(getNestedFbs().getCount(), 0u);

        ComponentStatusContainerPtr statusContainer;
        obj->getStatusContainer(&statusContainer);
        EXPECT_EQ(statusContainer.getStatus("ComponentStatus").getValue().toStdString(), "Error");
        const auto message = statusContainer.getStatusMessage("ComponentStatus").toStdString();
        EXPECT_NE(message.find("Signal field 'ValueType' must be one of: Auto, Float64, Int64, UInt64, String"), std::string::npos)
            << message;
    }
}

TEST_F(MqttSubscriberFbTest, JsonInitFromFileWrongPath)
{
    StartUp();
    daq::FunctionBlockPtr subFb;
    auto config = mqttDevice.getAvailableFunctionBlockTypes().get(SUB_FB_NAME).createDefaultConfig();
    config.setPropertyValue(PROPERTY_NAME_SUB_JSON_CONFIG_FILE, String("/justWrongPath/wrongFile.txt"));
    ASSERT_NO_THROW(subFb = mqttDevice.addFunctionBlock(SUB_FB_NAME, config));
    EXPECT_EQ(subFb.getFunctionBlocks().getCount(), 0u);
    ASSERT_TRUE(waitStatusChange(1500, subFb, Enumeration("ComponentStatusType", "Error", daqInstance.getContext().getTypeManager())));
    ASSERT_TRUE(waitStatusTheSame(1500, subFb, Enumeration("ComponentStatusType", "Error", daqInstance.getContext().getTypeManager())));
    EXPECT_EQ(subFb.getPropertyValue(PROPERTY_NAME_SUB_TOPIC).asPtr<IString>().toStdString(), "");
}

TEST_F(MqttSubscriberFbTest, DataTransfer)
{
    const auto topic = buildTopicName();
    const auto dataToSend = std::vector<std::vector<uint8_t>>{std::vector<uint8_t>{0x01, 0x02, 0x03, 0x04, 0x05},
                                                              std::vector<uint8_t>{0x11, 0x12, 0x13, 0x14},
                                                              std::vector<uint8_t>{0x21, 0x22, 0x23, 0x24, 0x25, 0x26},
                                                              std::vector<uint8_t>{0x31},
                                                              std::vector<uint8_t>{0x41, 0x42, 0x43, 0x44, 0x45}};
    std::vector<std::vector<uint8_t>> dataToReceive;
    std::vector<uint64_t> tsToReceive;
    std::vector<uint64_t> timePoints;

    CreateSubFB(topic, true, SDSM::SystemTime);

    auto signalList = getSignals();
    auto reader = daq::PacketReader(signalList[0]);
    auto getTime = []()
    {
        using namespace std::chrono;
        return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
    };

    timePoints.push_back(getTime());
    for (const auto& data : dataToSend)
    {
        mqtt::MqttMessage msg = {topic, data, 1, 0};
        onSignalsMessage(msg);
        timePoints.push_back(getTime());
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    while (!reader.getEmpty())
    {
        auto packet = reader.read();
        if (const auto eventPacket = packet.asPtrOrNull<IEventPacket>(); eventPacket.assigned())
        {
            continue;
        }
        if (const auto dataPacket = packet.asPtrOrNull<IDataPacket>(); dataPacket.assigned())
        {
            std::vector<uint8_t> readData(dataPacket.getDataSize());
            memcpy(readData.data(), dataPacket.getData(), dataPacket.getDataSize());
            dataToReceive.push_back(std::move(readData));
            const auto domainPacket = dataPacket.getDomainPacket();
            if (domainPacket.assigned())
                tsToReceive.push_back(*(reinterpret_cast<uint64_t*>(domainPacket.getRawData())));
        }
    }
    ASSERT_EQ(dataToSend.size(), dataToReceive.size());
    ASSERT_EQ(dataToSend, dataToReceive);

    ASSERT_EQ(dataToSend.size(), tsToReceive.size());
    ASSERT_EQ(timePoints.size(), tsToReceive.size() + 1);
    for (size_t i = 0; i < tsToReceive.size(); ++i)
    {
        EXPECT_GE(tsToReceive[i], timePoints[i]);
        EXPECT_LE(tsToReceive[i], timePoints[i + 1]);
    }
}

TEST_F(MqttSubscriberFbTest, WaitingData)
{
    const auto topic = buildTopicName();
    const auto dataToSend = std::vector<std::vector<uint8_t>>{std::vector<uint8_t>{0x01, 0x02, 0x03, 0x04, 0x05},
                                                              std::vector<uint8_t>{0x11, 0x12, 0x13, 0x14},
                                                              std::vector<uint8_t>{0x21, 0x22, 0x23, 0x24, 0x25, 0x26},
                                                              std::vector<uint8_t>{0x31},
                                                              std::vector<uint8_t>{0x41, 0x42, 0x43, 0x44, 0x45}};

    StartUp();

    auto config = mqttDevice.getAvailableFunctionBlockTypes().get(SUB_FB_NAME).createDefaultConfig();
    config.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, topic);
    config.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL, True);
    config.setPropertyValue(PROPERTY_NAME_SUB_DATA_TIMEOUT, 200);

    auto rawFB = mqttDevice.addFunctionBlock(SUB_FB_NAME, config);

    ASSERT_TRUE(waitStatusChange(1000, rawFB, Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager())));
    EXPECT_NE(rawFB.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Waiting for data"), std::string::npos);

    MqttAsyncClientWrapper publisher("testPublisherId");
    ASSERT_TRUE(publisher.connect("127.0.0.1"));

    ASSERT_TRUE(publisher.publishMsg(mqtt::MqttMessage{topic, dataToSend[0], 1, 0}));
    ASSERT_TRUE(waitStatusChange(1500, rawFB, Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager())));
    EXPECT_NE(rawFB.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Data has been received"), std::string::npos);

    ASSERT_TRUE(waitStatusChange(600, rawFB, Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager())));
    EXPECT_NE(rawFB.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Waiting for data"), std::string::npos);

    ASSERT_TRUE(publisher.publishMsg(mqtt::MqttMessage{topic, dataToSend[1], 1, 0}));
    ASSERT_TRUE(waitStatusChange(1500, rawFB, Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager())));
    EXPECT_NE(rawFB.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Data has been received"), std::string::npos);
    ASSERT_TRUE(publisher.publishMsg(mqtt::MqttMessage{topic, dataToSend[2], 1, 0}));
    ASSERT_TRUE(waitStatusTheSame(150, rawFB, Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager())));
    EXPECT_NE(rawFB.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Data has been received"), std::string::npos);

    ASSERT_TRUE(waitStatusChange(600, rawFB, Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager())));
    EXPECT_NE(rawFB.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Waiting for data"), std::string::npos);

    ASSERT_TRUE(waitStatusTheSame(600, rawFB, Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager())));
    EXPECT_NE(rawFB.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Waiting for data"), std::string::npos);

    rawFB.setPropertyValue(PROPERTY_NAME_SUB_DATA_TIMEOUT, 0);
    ASSERT_TRUE(waitStatusTheSame(600, rawFB, Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager())));
    EXPECT_NE(rawFB.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Waiting for data"), std::string::npos);
    ASSERT_TRUE(publisher.publishMsg(mqtt::MqttMessage{topic, dataToSend[3], 1, 0}));
    ASSERT_TRUE(waitStatusChange(1500, rawFB, Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager())));
    EXPECT_NE(rawFB.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Data has been received"), std::string::npos);
    ASSERT_TRUE(waitStatusTheSame(600, rawFB, Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager())));
    EXPECT_NE(rawFB.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Data has been received"), std::string::npos);
}

TEST_F(MqttSubscriberFbTest, NoProcessorLoadWithoutMessages)
{
    CreateSubFB(buildTopicName());

    const auto start = getProcessorTimeMs();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_LT(getProcessorTimeMs() - start, 100);
}

TEST_F(MqttSubscriberFbTest, DataTimeoutSetWithoutMessages)
{
    StartUp();
    const auto fb = AddSubFb(buildTopicName());
    fb.setPropertyValue(PROPERTY_NAME_SUB_DATA_TIMEOUT, 200);

    // Clears the "Waiting for data" status of the new subscription. Only the timeout can set it again.
    createDomainDataPacket(fb, 0);
    ASSERT_TRUE(waitStatusChange(1500, fb, Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager())));
}

TEST_F(MqttSubscriberFbSharedTopicTest, BothFbsGetMessages)
{
    const auto fb0 = addFb();
    const auto fb1 = addFb();

    ASSERT_TRUE(publisher.publishMsg(topic, "1"));
    // The subscription of the second FB also brings the retained message to the first one.
    EXPECT_EQ(readUntil(fb0.reader, "1"), (Messages{topic, "1"}));
    EXPECT_EQ(readUntil(fb1.reader, "1"), Messages{"1"});
}

TEST_F(MqttSubscriberFbSharedTopicTest, FirstFbRemoved)
{
    const auto fb0 = addFb();
    const auto fb1 = addFb();

    mqttDevice.removeFunctionBlock(fb0.fb);
    ASSERT_TRUE(publisher.publishMsg(topic, "1"));
    EXPECT_EQ(readUntil(fb1.reader, "1"), Messages{"1"});
}

TEST_F(MqttSubscriberFbSharedTopicTest, SecondFbRemoved)
{
    const auto fb0 = addFb();
    const auto fb1 = addFb();

    mqttDevice.removeFunctionBlock(fb1.fb);
    ASSERT_TRUE(publisher.publishMsg(topic, "1"));
    EXPECT_EQ(readUntil(fb0.reader, "1"), (Messages{topic, "1"}));
}

TEST_F(MqttSubscriberFbSharedTopicTest, FbChangesTopic)
{
    const auto fb0 = addFb();
    const auto fb1 = addFb();

    fb1.fb.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, otherTopic);
    EXPECT_EQ(readUntil(fb1.reader, otherTopic), Messages{otherTopic});
    ASSERT_TRUE(publisher.publishMsg(topic, "1"));
    ASSERT_TRUE(publisher.publishMsg(otherTopic, "2"));
    EXPECT_EQ(readUntil(fb0.reader, "1"), (Messages{topic, "1"}));
    EXPECT_EQ(readUntil(fb1.reader, "2"), Messages{"2"});

    fb1.fb.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, topic);
    EXPECT_EQ(readUntil(fb1.reader, topic), Messages{topic});
    ASSERT_TRUE(publisher.publishMsg(topic, "3"));
    EXPECT_EQ(readUntil(fb0.reader, "3"), (Messages{topic, "3"}));
    EXPECT_EQ(readUntil(fb1.reader, "3"), Messages{"3"});
}

TEST_F(MqttSubscriberFbReconnectionTest, SessionDeleted)
{
    const auto fb = addFb();
    ASSERT_TRUE(loseConnection(true));

    // The new subscription brings the retained message again.
    EXPECT_EQ(readUntil(fb.reader, topic, reconnectionTimeoutMs), Messages{topic});
    ASSERT_TRUE(publisher.publishMsg(topic, "1"));
    EXPECT_EQ(readUntil(fb.reader, "1"), Messages{"1"});
}

TEST_F(MqttSubscriberFbReconnectionTest, TopicChangedWithoutConnection)
{
    const auto fb = addFb();
    ASSERT_TRUE(loseConnection(false));

    fb.fb.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, otherTopic);
    EXPECT_EQ(fb.fb.getStatusContainer().getStatusMessage("ComponentStatus"), "Waiting for data for the topic: " + otherTopic);
    EXPECT_EQ(readUntil(fb.reader, otherTopic, reconnectionTimeoutMs), Messages{otherTopic});
    ASSERT_TRUE(publisher.publishMsg(topic, "1"));
    ASSERT_TRUE(publisher.publishMsg(otherTopic, "2"));
    EXPECT_EQ(readUntil(fb.reader, "2"), Messages{"2"});
}

TEST_F(MqttSubscriberFbTest, CheckRawFbFullDataTransfer)
{
    const std::string topic = buildTopicName();

    StartUp();

    auto config = mqttDevice.getAvailableFunctionBlockTypes().get(SUB_FB_NAME).createDefaultConfig();

    config.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, topic);
    config.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL, True);
    auto singal = mqttDevice.addFunctionBlock(SUB_FB_NAME, config).getSignals()[0];
    auto reader = daq::PacketReader(singal);

    MqttAsyncClientWrapper publisher("testPublisherId");
    ASSERT_TRUE(publisher.connect("127.0.0.1"));

    const auto dataToSend = std::vector<std::vector<uint8_t>>{std::vector<uint8_t>{0x01, 0x02, 0x03, 0x04, 0x05},
                                                              std::vector<uint8_t>{0x11, 0x12, 0x13, 0x14},
                                                              std::vector<uint8_t>{0x21, 0x22, 0x23, 0x24, 0x25, 0x26},
                                                              std::vector<uint8_t>{0x31},
                                                              std::vector<uint8_t>{0x41, 0x42, 0x43, 0x44, 0x45}};
    std::vector<std::vector<uint8_t>> dataToReceive;

    for (const auto& data : dataToSend)
    {
        mqtt::MqttMessage msg = {topic, data, 1, 0};
        ASSERT_TRUE(publisher.publishMsg(msg));
    }
    helper::utils::Timer tmr(3000, true);
    while ((!reader.getEmpty() || !tmr.expired()) && dataToReceive.size() != dataToSend.size())
    {
        auto packet = reader.read();
        if (const auto eventPacket = packet.asPtrOrNull<IEventPacket>(); eventPacket.assigned())
        {
            continue;
        }
        if (const auto dataPacket = packet.asPtrOrNull<IDataPacket>(); dataPacket.assigned())
        {
            std::vector<uint8_t> readData(dataPacket.getDataSize());
            memcpy(readData.data(), dataPacket.getData(), dataPacket.getDataSize());
            dataToReceive.push_back(std::move(readData));
        }
    }

    ASSERT_EQ(dataToSend.size(), dataToReceive.size());
    ASSERT_EQ(dataToSend, dataToReceive);
}

TEST_F(MqttSubscriberFbTest, CheckRawFbFullDataTransferWithReconfiguring)
{
    const std::string topic0 = buildTopicName("0");
    const std::string topic1 = buildTopicName("1");
    const auto dataToSend = std::vector<std::vector<uint8_t>>{std::vector<uint8_t>{0x01, 0x02, 0x03, 0x04, 0x05},
                                                              std::vector<uint8_t>{0x11, 0x12, 0x13, 0x14}};
    std::vector<std::vector<uint8_t>> dataToReceive;

    StartUp();

    auto config = mqttDevice.getAvailableFunctionBlockTypes().get(SUB_FB_NAME).createDefaultConfig();
    config.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, topic0);
    config.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL, True);
    auto rawFB = mqttDevice.addFunctionBlock(SUB_FB_NAME, config);
    auto singal = rawFB.getSignals()[0];
    auto reader = daq::PacketReader(singal);

    MqttAsyncClientWrapper publisher("testPublisherId");
    ASSERT_TRUE(publisher.connect("127.0.0.1"));
    ASSERT_TRUE(waitStatusChange(1000, rawFB, Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager())));
    EXPECT_NE(rawFB.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Waiting for data"), std::string::npos);

    mqtt::MqttMessage msg = {topic0, dataToSend[0], 2, 0};
    ASSERT_TRUE(publisher.publishMsg(msg));

    auto readerLambda = [&reader, &dataToReceive]()
    {
        helper::utils::Timer tmr(1000, true);
        while (!reader.getEmpty() || !tmr.expired())
        {
            auto packet = reader.read();
            if (const auto eventPacket = packet.asPtrOrNull<IEventPacket>(); eventPacket.assigned())
            {
                continue;
            }
            if (const auto dataPacket = packet.asPtrOrNull<IDataPacket>(); dataPacket.assigned())
            {
                std::vector<uint8_t> readData(dataPacket.getDataSize());
                memcpy(readData.data(), dataPacket.getData(), dataPacket.getDataSize());
                dataToReceive.push_back(std::move(readData));
            }
        }
    };

    EXPECT_TRUE(waitStatusChange(1000, rawFB, Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager())));
    EXPECT_TRUE(rawFB.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Data has been received") != std::string::npos);

    readerLambda();
    ASSERT_EQ(dataToReceive.size(), 1u);
    ASSERT_EQ(dataToSend[0], dataToReceive[0]);

    dataToReceive.clear();

    ASSERT_NO_THROW(rawFB.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, topic1));
    EXPECT_TRUE(waitStatusChange(1000, rawFB, Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager())));
    EXPECT_NE(rawFB.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Waiting for data"), std::string::npos);

    msg = {topic1, dataToSend[1], 2, 0};
    ASSERT_TRUE(publisher.publishMsg(msg));

    EXPECT_TRUE(waitStatusChange(1000, rawFB, Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager())));
    EXPECT_TRUE(rawFB.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Data has been received") != std::string::npos);

    readerLambda();
    ASSERT_EQ(dataToReceive.size(), 1u);
    ASSERT_EQ(dataToSend[1], dataToReceive[0]);
}

TEST_F(MqttSubscriberFbTest, DomainDataPacketWithTheSameTS)
{
    using namespace std::chrono;
    const std::string warnMsg("Domain signal value for one of the received messages is the same as previous.");
    const auto topic = buildTopicName();

    StartUp();

    auto config = mqttDevice.getAvailableFunctionBlockTypes().get(SUB_FB_NAME).createDefaultConfig();
    config.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, topic);
    config.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL, True);
    config.setPropertyValue(PROPERTY_NAME_SUB_PREVIEW_SIGNAL_TS_MODE, static_cast<int>(SDSM::SystemTime));
    config.setPropertyValue(PROPERTY_NAME_SUB_DATA_TIMEOUT, 0);
    auto fb = mqttDevice.addFunctionBlock(SUB_FB_NAME, config);

    auto getTime = []() { return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count(); };
    auto getStatusMsg = [&]() { return fb.getStatusContainer().getStatusMessage("ComponentStatus").toStdString(); };


    const auto warning = Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager());
    const auto ok = Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager());

    const auto ts = getTime();
    auto packet = createDomainDataPacket(fb, ts);
    ASSERT_TRUE(waitStatusTheSame(1500, fb, ok));

    packet = createDomainDataPacket(fb, ts);
    ASSERT_TRUE(waitStatusChange(1500, fb, warning));
    EXPECT_NE(getStatusMsg().find(warnMsg), std::string::npos);

    packet = createDomainDataPacket(fb, getTime());
    ASSERT_TRUE(waitStatusTheSame(1500, fb, warning));
    EXPECT_NE(getStatusMsg().find(warnMsg), std::string::npos);

    // reconfiguring should reset warning
    fb.setPropertyValue(PROPERTY_NAME_SUB_QOS, 2);

    ASSERT_TRUE(waitStatusTheSame(1500, fb, warning));
    EXPECT_EQ(getStatusMsg().find(warnMsg), std::string::npos);
    EXPECT_NE(getStatusMsg().find("Waiting for data"), std::string::npos);

    packet = createDomainDataPacket(fb, getTime());

    ASSERT_TRUE(waitStatusChange(1500, fb, ok));
    EXPECT_EQ(getStatusMsg().find(warnMsg), std::string::npos);

    packet = createDomainDataPacket(fb, getTime());

    ASSERT_TRUE(waitStatusTheSame(1500, fb, ok));
    EXPECT_EQ(getStatusMsg().find(warnMsg), std::string::npos);
}
