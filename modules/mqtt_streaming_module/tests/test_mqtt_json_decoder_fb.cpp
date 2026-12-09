#include "MqttAsyncClientWrapper.h"
#include "mqtt_streaming_helper/timer.h"
#include "mqtt_streaming_module/mqtt_json_decoder_fb_impl.h"
#include "mqtt_streaming_module/mqtt_subscriber_fb_impl.h"
#include "mqtt_streaming_protocol/utils.h"
#include "test_daq_test_helper.h"
#include "test_data.h"
#include <chrono>
#include <cmath>
#include <coreobjects/property_factory.h>
#include <coreobjects/property_object_factory.h>
#include <iomanip>
#include <limits>
#include <mqtt_streaming_module/constants.h>
#include <opendaq/event_packet_params.h>
#include <opendaq/reader_factory.h>
#include <testutils/testutils.h>
#include <thread>
#include <variant>

using namespace daq;
using namespace daq::modules::mqtt_streaming_module;
using DDSM = mqtt::MqttDataWrapper::DomainSignalMode;
using DVT = mqtt::MqttDataWrapper::ValueType;

namespace
{
template <typename T>
struct is_pair : std::false_type
{
};

template <typename T1, typename T2>
struct is_pair<std::pair<T1, T2>> : std::true_type
{
};

bool almostEqual(double a, double b, double relEpsilon = 1e-9, double absEpsilon = 1e-12)
{
    return std::fabs(a - b) <= std::max(absEpsilon, relEpsilon * std::max(std::fabs(a), std::fabs(b)));
}
template <typename T>
bool almostEqual(const std::vector<T>& a, const std::vector<T>& b, double relEpsilon = 1e-9, double absEpsilon = 1e-12)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
    {
        if (!almostEqual(a[i], b[i], relEpsilon, absEpsilon))
            return false;
    }
    return true;
}

template <typename T>
bool equal(const std::vector<T>& a, const std::vector<T>& b)
{
    if (a.size() != b.size())
        return false;
    if constexpr (std::is_same_v<double, T> || std::is_same_v<float, T>)
    {
        return almostEqual(a, b);
    }
    else
    {
        return a == b;
    }
}

template <typename T>
bool equal(T a, T b)
{
    if constexpr (std::is_same_v<double, T> || std::is_same_v<float, T>)
    {
        return almostEqual(a, b);
    }
    else
    {
        return a == b;
    }
}

template <typename T>
bool equalTs(T a, T b)
{
    const auto convertedA = mqtt::utils::numericToMicroseconds(a);
    const auto convertedB = mqtt::utils::numericToMicroseconds(b);
    return (convertedA == convertedB && convertedA != 0);
}

template <typename T>
bool equalTs(const std::vector<T>& a, const std::vector<T>& b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
    {
        if (!equalTs<T>(a[i], b[i]))
            return false;
    }
    return true;
}

bool equalTs(const std::string& a, uint64_t b)
{
    return (mqtt::utils::toUnixTicks(a) == b && b != 0);
}

[[maybe_unused]]
bool equalTs(uint64_t b, const std::string& a)
{
    return equalTs(a, b);
}

bool equalTs(const std::vector<std::string>& a, const std::vector<uint64_t>& b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
    {
        if (!equalTs(a[i], b[i]))
            return false;
    }
    return true;
}

[[maybe_unused]]
bool equalTs(const std::vector<uint64_t>& b, const std::vector<std::string>& a)
{
    return equalTs(a, b);
}

std::string doubleToString(double value, int precision = 12)
{
    std::ostringstream out;
    out << std::fixed << std::setprecision(precision) << value;
    return out.str();
}

template <typename vT, typename tsT>
void merge(const std::vector<std::pair<vT, tsT>>& input, std::vector<std::pair<std::vector<vT>, std::vector<tsT>>>& output)
{
    std::vector<vT> data;
    std::vector<tsT> ts;
    for (const auto& [sData, sTs] : input)
    {
        data.push_back(sData);
        ts.push_back(sTs);
    }
    output.emplace_back(std::pair(std::move(data), std::move(ts)));
}

template <typename T>
std::string replacePlaceholder(const std::string& jsonTemplate, const std::string& ph, const T& value)
{
    std::string result = jsonTemplate;
    size_t pos = result.find(ph);
    if (pos != std::string::npos)
    {
        std::string replacement;
        if constexpr (std::is_same_v<T, std::string>)
        {
            replacement = '"' + value + '"';
        }
        else if constexpr (std::is_same_v<T, double> || std::is_same_v<T, float>)
        {
            replacement = doubleToString(value);
        }
        else if constexpr (mqtt::is_std_vector_v<T>)
        {
            replacement = "[";
            for (size_t i = 0; i < value.size(); ++i)
            {
                if (i > 0)
                    replacement += ", ";
                if constexpr (std::is_same_v<mqtt::sample_type_t<T>, double> || std::is_same_v<mqtt::sample_type_t<T>, float>)
                    replacement += doubleToString(value[i]);
                else if constexpr (std::is_same_v<mqtt::sample_type_t<T>, std::string>)
                    replacement += '"' + value[i] + '"';
                else
                    replacement += std::to_string(value[i]);
            }
            replacement += "]";
        }
        else
        {
            replacement = std::to_string(value);
        }
        result.replace(pos, ph.length(), replacement);
    }
    return result;
}

template <typename vT, typename tsT>
std::vector<std::string> replacePlaceholders(const std::vector<std::pair<vT, tsT>>& data, const std::string& jsonTemplate)
{
    std::vector<std::string> result;
    for (const auto& [value, ts] : data)
    {
        auto str = replacePlaceholder(jsonTemplate, "<placeholder_value>", value);
        str = replacePlaceholder(str, "<placeholder_ts>", ts);
        result.push_back(str);
    }
    return result;
}

std::string extractFieldName(const std::string& jsonTemplate, const std::string& valuePh)
{
    const size_t pos = jsonTemplate.find(valuePh);
    if (pos == std::string::npos)
        return "";

    const auto extractKeyBefore = [&](size_t from, std::string& key) -> size_t
    {
        const size_t closeQ = jsonTemplate.rfind('"', from);
        if (closeQ == std::string::npos)
            return std::string::npos;
        const size_t openQ = jsonTemplate.rfind('"', closeQ - 1);
        if (openQ == std::string::npos)
            return std::string::npos;
        key = jsonTemplate.substr(openQ + 1, closeQ - openQ - 1);
        return openQ;
    };

    std::vector<std::string> segments;
    size_t scanFrom = std::string::npos;

    {
        std::string key;
        scanFrom = extractKeyBefore(pos, key);
        if (scanFrom == std::string::npos)
            return "";
        segments.push_back(key);
    }

    // walk up ancestor objects by finding the '{' that opens each level
    while (scanFrom > 0)
    {
        // scan backwards for the '{' at depth 0 that opens the current object
        int depth = 0;
        size_t p = scanFrom;
        size_t bracePos = std::string::npos;
        while (p > 0)
        {
            --p;
            const char c = jsonTemplate[p];
            if (c == '}')
                ++depth;
            else if (c == '{')
            {
                if (depth == 0)
                {
                    bracePos = p;
                    break;
                }
                --depth;
            }
        }
        if (bracePos == std::string::npos)
            break;

        size_t q = bracePos;
        while (q > 0 && std::isspace(static_cast<unsigned char>(jsonTemplate[q - 1])))
            --q;
        if (q == 0 || jsonTemplate[q - 1] != ':')
            break;  // root object — no parent key
        --q;  // skip ':'

        std::string ancestorKey;
        const size_t ancestorOpenQ = extractKeyBefore(q, ancestorKey);
        if (ancestorOpenQ == std::string::npos)
            break;

        segments.push_back(ancestorKey);
        scanFrom = ancestorOpenQ;
    }

    std::reverse(segments.begin(), segments.end());

    std::string result;
    for (size_t i = 0; i < segments.size(); ++i)
    {
        if (i > 0)
            result += '.';
        result += segments[i];
    }
    return result;
}

template <typename vT, typename tsT0, typename tsT1>
bool compareData(const std::vector<std::pair<vT, tsT0>>& data0, const std::vector<std::pair<vT, tsT1>>& data1, bool compareTs = true)
{
    if (data0.size() != data1.size())
        return false;
    for (std::size_t i = 0; i < data0.size(); ++i)
    {
        const auto& [value0, ts0] = data0[i];
        const auto& [value1, ts1] = data1[i];
        if (!equal(value0, value1))
            return false;
        if (compareTs)
        {
            if (!equalTs(ts0, ts1))
                return false;
        }
    }
    return true;
}

template <typename vT, typename tsT>
bool compareData(const std::vector<std::pair<vT, tsT>>& data0, const std::vector<vT>& data1)
{
    if (data0.size() != data1.size())
        return false;
    for (std::size_t i = 0; i < data0.size(); ++i)
    {
        const auto& [value0, _] = data0[i];
        const auto& value1 = data1[i];

        if (!equal(value0, value1))
            return false;
    }
    return true;
}

template <typename T>
bool copyData(T& destination, const DataPacketPtr source)
{
    auto checkType = [](SampleType type) -> bool
    {
        switch (type)
        {
            case SampleType::Float32:
            case SampleType::Float64:
            case SampleType::UInt8:
            case SampleType::Int8:
            case SampleType::UInt16:
            case SampleType::Int16:
            case SampleType::UInt32:
            case SampleType::Int32:
            case SampleType::UInt64:
            case SampleType::Int64:
            case SampleType::RangeInt64:
            case SampleType::ComplexFloat32:
            case SampleType::ComplexFloat64:
                return true;
            case SampleType::String:
            case SampleType::Binary:
            case SampleType::Struct:
            case SampleType::Invalid:
            case SampleType::Null:
            case SampleType::_count:
                return false;
        }
        return true;
    };

    const auto dataType = source.getDataDescriptor().getSampleType();
    if (checkType(dataType) && getSampleSize(dataType) != sizeof(mqtt::sample_type_t<T>))
        return false;
    if constexpr (std::is_same_v<T, std::string>)
    {
        destination = std::string(static_cast<char*>(source.getData()), source.getDataSize());
    }
    else if constexpr (mqtt::is_std_vector_v<T>)
    {
        destination.resize(source.getSampleCount());
        memcpy(destination.data(), source.getRawData(), source.getSampleCount() * getSampleSize(dataType));
    }
    else
    {
        memcpy(&destination, source.getData(), sizeof(destination));
    }
    return true;
}

template <typename T>
std::vector<T> read(PacketReaderPtr reader, const SignalPtr signal, int timeoutMs = 1000)
{
    std::vector<T> result;

    auto timer = helper::utils::Timer(timeoutMs);
    while (!reader.getEmpty() || !timer.expired())
    {
        if (reader.getEmpty())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        auto packet = reader.read();
        if (packet.getType() == PacketType::Event)
        {
            continue;
        }

        if (packet.getType() == PacketType::Data)
        {
            const auto dataPacket = packet.asPtr<IDataPacket>();
            if constexpr (is_pair<T>::value)
            {
                T dataToReceiveEntry;
                bool ok = true;
                ok &= copyData(dataToReceiveEntry.first, dataPacket);
                if (signal.getDomainSignal().assigned())
                    ok &= copyData(dataToReceiveEntry.second, dataPacket.getDomainPacket());
                if (!ok)
                    break;
                result.push_back(dataToReceiveEntry);
            }
            else
            {
                T dataToReceiveEntry;
                bool ok = copyData(dataToReceiveEntry, dataPacket);
                if (!ok)
                    break;
                result.push_back(dataToReceiveEntry);
            }
        }
    }

    return result;
}

// The timeout only matters when the condition never holds
template <typename Condition>
bool waitFor(Condition condition, std::chrono::milliseconds timeout = std::chrono::seconds(10))
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!condition())
    {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// Reads packets of any type until dataPacketCount data packets have arrived. With 0 it returns what is already queued.
std::vector<PacketPtr> readPackets(const PacketReaderPtr& reader, size_t dataPacketCount)
{
    std::vector<PacketPtr> packets;
    size_t dataPackets = 0;
    waitFor(
        [&]
        {
            while (!reader.getEmpty())
            {
                auto packet = reader.read();
                if (packet.getType() == PacketType::Data)
                    ++dataPackets;
                packets.push_back(std::move(packet));
            }
            return dataPackets >= dataPacketCount;
        });
    return packets;
}

template <typename T>
std::vector<T> valuesOf(const DataPacketPtr& packet)
{
    if constexpr (std::is_same_v<T, std::string>)
    {
        return {std::string(static_cast<const char*>(packet.getData()), packet.getDataSize())};
    }
    else
    {
        const auto* data = static_cast<const T*>(packet.getData());
        return std::vector<T>(data, data + packet.getSampleCount());
    }
}

SampleType sampleTypeOf(const PacketPtr& eventPacket)
{
    const auto parameters = eventPacket.asPtr<IEventPacket>().getParameters();
    return parameters.get(event_packet_param::DATA_DESCRIPTOR).asPtr<IDataDescriptor>().getSampleType();
}
} // namespace

namespace daq::modules::mqtt_streaming_module
{
class MqttJsonDecoderFbHelper : public DaqTestHelper
{
public:
    daq::FunctionBlockPtr decoderObj;

    void onSignalsMessage(const mqtt::MqttMessage& msg)
    {
        mqtt::MqttAsyncClient unused;
        auto fb = reinterpret_cast<MqttSubscriberFbImpl*>(*subMqttFb);
        fb->onSignalsMessage(unused, msg);
    }

    void CreateJsonFb(const std::string& topic)
    {
        auto config = PropertyObject();
        config.addProperty(StringProperty(PROPERTY_NAME_SUB_TOPIC, String("")));
        const auto fbType = FunctionBlockType(SUB_FB_NAME, SUB_FB_NAME, "", config);
        config.setPropertyValue(PROPERTY_NAME_SUB_TOPIC, topic);
        subMqttFb = new MqttSubscriberFbImpl(NullContext(), nullptr, fbType, nullptr, config);
    }

    void CreateDecoderFB(std::string topic, std::string valueF, DDSM mode, std::string tsF, std::string unitSymbol = "")
    {
        CreateJsonFb(topic);
        AddDecoderFb(valueF, mode, tsF, unitSymbol);
    }

    daq::FunctionBlockPtr AddDecoderFb(std::string valueF, DDSM mode, std::string tsF, std::string unitSymbol = "")
    {
        daq::StringPtr typeId = daq::String(JSON_DECODER_FB_NAME);
        auto config = subMqttFb.getAvailableFunctionBlockTypes().get(JSON_DECODER_FB_NAME).createDefaultConfig();

        config.setPropertyValue(PROPERTY_NAME_DEC_TS_MODE, static_cast<int>(mode));
        config.setPropertyValue(PROPERTY_NAME_DEC_VALUE_NAME, valueF);
        // The tests built on this helper check how the sample type follows the message
        config.setPropertyValue(PROPERTY_NAME_DEC_VALUE_TYPE, static_cast<int>(DVT::Auto));
        config.setPropertyValue(PROPERTY_NAME_DEC_TS_NAME, tsF);
        config.setPropertyValue(PROPERTY_NAME_DEC_UNIT, unitSymbol);
        decoderObj = subMqttFb.addFunctionBlock(typeId, config);
        return decoderObj;
    }

    daq::FunctionBlockPtr CreateTypedDecoderFb(
        const std::string& topic, const std::string& valueF, DVT valueType, DDSM mode = DDSM::None, const std::string& tsF = "")
    {
        CreateJsonFb(topic);
        auto config = subMqttFb.getAvailableFunctionBlockTypes().get(JSON_DECODER_FB_NAME).createDefaultConfig();
        config.setPropertyValue(PROPERTY_NAME_DEC_VALUE_NAME, valueF);
        config.setPropertyValue(PROPERTY_NAME_DEC_VALUE_TYPE, static_cast<int>(valueType));
        config.setPropertyValue(PROPERTY_NAME_DEC_TS_MODE, static_cast<int>(mode));
        config.setPropertyValue(PROPERTY_NAME_DEC_TS_NAME, tsF);
        decoderObj = subMqttFb.addFunctionBlock(JSON_DECODER_FB_NAME, config);
        return decoderObj;
    }

    void sendMessage(const std::string& topic, const std::string& json)
    {
        onSignalsMessage({topic, std::vector<uint8_t>(json.begin(), json.end()), 1, 0});
    }

    std::string decoderStatusMessage()
    {
        return decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString();
    }

    bool waitForDecoderStatusMessage(const std::string& part)
    {
        return waitFor([&] { return decoderStatusMessage().find(part) != std::string::npos; });
    }

    auto getSignals()
    {
        return decoderObj.getSignals();
    }

    std::string buildTopicName(const std::string& postfix = "")
    {
        return std::string("test/topic/") + std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()) + postfix;
    }

    std::string buildClientId()
    {
        return std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()) + "_ClientId";
    }

    template <typename vT, typename tsT>
    std::vector<std::pair<vT, uint64_t>> transferData(const std::vector<std::pair<vT, tsT>>& data, const std::string& jsonDataTemplate)
    {
        return transferData<vT, tsT, std::pair<vT, uint64_t>>(data, jsonDataTemplate);
    }

    // Sends a ready-made JSON message (no placeholders) to a freshly created decoder FB
    template <typename returnT>
    std::vector<returnT> transferRawMessage(const std::string& json, const std::string& valueF, DDSM mode, const std::string& tsF = "")
    {
        const auto topic = buildTopicName();
        CreateDecoderFB(topic, valueF, mode, tsF);

        auto signal = getSignals()[0];
        auto reader = daq::PacketReader(signal);

        onSignalsMessage({topic, std::vector<uint8_t>(json.begin(), json.end()), 1, 0});
        return read<returnT>(reader, signal, 1000);
    }

    template <typename vT, typename tsT>
    std::vector<std::pair<std::vector<vT>, std::vector<uint64_t>>>
    transferData(const std::vector<std::pair<std::vector<vT>, std::vector<tsT>>>& data, const std::string& jsonDataTemplate)
    {
        return transferData<std::vector<vT>, std::vector<tsT>, std::pair<std::vector<vT>, std::vector<uint64_t>>>(data, jsonDataTemplate);
    }

    template <typename vT, typename tsT>
    std::vector<vT> transferDataWithoutDomain(const std::vector<std::pair<vT, tsT>>& data, const std::string& jsonDataTemplate)
    {
        return transferData<vT, tsT, vT>(data, jsonDataTemplate);
    }

    template <typename vT, typename tsT>
    std::vector<std::pair<vT, tsT>> transferDataWithSystemTime(const std::vector<std::pair<vT, tsT>>& data, const std::string& jsonDataTemplate, std::vector<uint64_t>& timePoints)
    {
        return transferDataWithSystemTime<vT, tsT, std::pair<vT, tsT>>(data, jsonDataTemplate, timePoints);
    }

private:
    template <typename vT, typename tsT, typename returnT> std::vector<returnT> transferData(const std::vector<std::pair<vT, tsT>>& data, const std::string& jsonDataTemplate)
    {
        const auto topic = buildTopicName();
        std::string valueF = extractFieldName(jsonDataTemplate, "<placeholder_value>");
        std::string tsF;
        if constexpr (is_pair<returnT>::value)
        {
            tsF = extractFieldName(jsonDataTemplate, "<placeholder_ts>");
        }
        DDSM mode = DDSM::None;
        if (!tsF.empty())
        {
            mode = DDSM::ExtractFromMessage;
        }
        CreateDecoderFB(topic, valueF, mode, tsF);

        auto signal = getSignals()[0];
        auto reader = daq::PacketReader(signal);

        auto msgs = replacePlaceholders(data, jsonDataTemplate);
        for (const auto& str : msgs)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            onSignalsMessage({topic, std::vector<uint8_t>(str.begin(), str.end()), 1, 0});
        }

        std::vector<returnT> dataToReceive = read<returnT>(reader, signal, 1000);
        return dataToReceive;
    }

    template <typename vT, typename tsT, typename returnT> std::vector<returnT> transferDataWithSystemTime(const std::vector<std::pair<vT, tsT>>& data, const std::string& jsonDataTemplate, std::vector<uint64_t>& timePoints)
    {
        const auto topic = buildTopicName();
        std::string valueF = extractFieldName(jsonDataTemplate, "<placeholder_value>");
        CreateDecoderFB(topic, valueF, DDSM::ExternalTimestamp, "");

        auto signal = getSignals()[0];
        auto reader = daq::PacketReader(signal);

        auto getTime = []()
        {
            using namespace std::chrono;
            return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
        };
        auto msgs = replacePlaceholders(data, jsonDataTemplate);
        timePoints.push_back(getTime());
        for (const auto& str : msgs)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            onSignalsMessage({topic, std::vector<uint8_t>(str.begin(), str.end()), 1, 0});
            timePoints.push_back(getTime());
        }

        std::vector<returnT> dataToReceive = read<returnT>(reader, signal, 1000);
        return dataToReceive;
    }
};

class MqttJsonDecoderFbTest : public testing::Test, public MqttJsonDecoderFbHelper
{
};

class MqttJsonFbCommunicationTest : public testing::Test, public MqttJsonDecoderFbHelper
{
public:
    using data_set_t = std::vector<std::pair<double, uint64_t>>;

    struct Result
    {
        bool mqttFbProblem = false;
        bool publishingProblem = false;
        data_set_t dataReceived;
    };

    Result processTransfer(const std::string& url, const uint16_t port, const std::string& topic, const data_set_t& dataSet, daq::SignalPtr signal)
    {
        Result result;

        auto reader = daq::PacketReader(signal);

        MqttAsyncClientWrapper publisher(buildClientId());
        result.mqttFbProblem = !publisher.connect(url + ':' + std::to_string(port));
        if (result.mqttFbProblem)
            return result;

        for (const auto& [value, ts] : dataSet)
        {
            auto str = VALID_JSON_DATA_0;
            str = replacePlaceholder(str, "<placeholder_ts>", ts);
            str = replacePlaceholder(str, "<placeholder_value>", value);
            result.publishingProblem = !publisher.publishMsg({topic, std::vector<uint8_t>(str.begin(), str.end()), 1, 0});
            if (result.publishingProblem)
                return result;
        }
        result.dataReceived = read<std::pair<double, uint64_t>>(reader, signal, 2000);
        return result;
    };
};

class MqttJsonFbRightJsonConfigPTest : public ::testing::TestWithParam<std::pair<std::string, int>>,
                                       public MqttJsonDecoderFbHelper
{
};
class MqttJsonFbWrongJsonConfigPTest : public ::testing::TestWithParam<std::string>, public MqttJsonDecoderFbHelper
{
};
class MqttJsonFbDoubleDataPTest : public ::testing::TestWithParam<std::vector<std::pair<double, uint64_t>>>,
                                  public MqttJsonDecoderFbHelper
{
};
class MqttJsonFbIntDataPTest : public ::testing::TestWithParam<std::vector<std::pair<int64_t, uint64_t>>>,
                               public MqttJsonDecoderFbHelper
{
};
class MqttJsonFbStringDataPTest : public ::testing::TestWithParam<std::vector<std::pair<std::string, uint64_t>>>,
                                  public MqttJsonDecoderFbHelper
{
};
class MqttJsonFbStringTsPTest : public ::testing::TestWithParam<std::vector<std::pair<double, std::string>>>,
                                public MqttJsonDecoderFbHelper
{
};
class MqttJsonFbUnitPTest : public ::testing::TestWithParam<std::pair<std::string, std::vector<std::string>>>,
                            public MqttJsonDecoderFbHelper
{
};

struct AcceptedValue
{
    DVT valueType;
    std::string json;
    std::variant<std::vector<double>, std::vector<int64_t>, std::vector<uint64_t>, std::vector<std::string>> expected;
};

void PrintTo(const AcceptedValue& param, std::ostream* os)
{
    *os << mqtt::MqttDataWrapper::ValueTypeNames.get(static_cast<int>(param.valueType)).toStdString() << " " << param.json;
}

class MqttJsonFbAcceptedValuePTest : public ::testing::TestWithParam<AcceptedValue>, public MqttJsonDecoderFbHelper
{
};

struct RejectedValue
{
    DVT valueType;
    std::string json;
    std::string error;
};

void PrintTo(const RejectedValue& param, std::ostream* os)
{
    *os << mqtt::MqttDataWrapper::ValueTypeNames.get(static_cast<int>(param.valueType)).toStdString() << " " << param.json;
}

class MqttJsonFbRejectedValuePTest : public ::testing::TestWithParam<RejectedValue>, public MqttJsonDecoderFbHelper
{
};

struct ParsingError
{
    DVT valueType;
    DDSM mode;
    std::string json;
    std::string statusMessage;
};

void PrintTo(const ParsingError& param, std::ostream* os)
{
    *os << mqtt::MqttDataWrapper::ValueTypeNames.get(static_cast<int>(param.valueType)).toStdString() << " mode "
        << static_cast<int>(param.mode) << " " << param.json;
}

class MqttJsonFbParsingErrorPTest : public ::testing::TestWithParam<ParsingError>, public MqttJsonDecoderFbHelper
{
};

// A message and the error it causes
class MqttJsonFbRejectedTimestampPTest : public ::testing::TestWithParam<std::pair<std::string, std::string>>,
                                         public MqttJsonDecoderFbHelper
{
};
} // namespace daq::modules::mqtt_streaming_module

TEST_F(MqttJsonDecoderFbTest, DefaultConfig)
{
    daq::PropertyObjectPtr defaultConfig = MqttJsonDecoderFbImpl::CreateType().createDefaultConfig();

    ASSERT_TRUE(defaultConfig.assigned());

    EXPECT_EQ(defaultConfig.getAllProperties().getCount(), 5u);

    ASSERT_TRUE(defaultConfig.hasProperty(PROPERTY_NAME_DEC_VALUE_NAME));
    ASSERT_EQ(defaultConfig.getProperty(PROPERTY_NAME_DEC_VALUE_NAME).getValueType(), CoreType::ctString);
    EXPECT_EQ(defaultConfig.getPropertyValue(PROPERTY_NAME_DEC_VALUE_NAME).asPtr<IString>().getLength(), 0u);
    EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_DEC_VALUE_NAME).getVisible());

    ASSERT_TRUE(defaultConfig.hasProperty(PROPERTY_NAME_DEC_VALUE_TYPE));
    ASSERT_EQ(defaultConfig.getProperty(PROPERTY_NAME_DEC_VALUE_TYPE).getValueType(), CoreType::ctInt);
    EXPECT_EQ(defaultConfig.getPropertyValue(PROPERTY_NAME_DEC_VALUE_TYPE).asPtr<IInteger>(), static_cast<int>(DVT::Float64));
    EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_DEC_VALUE_TYPE).getVisible());
    // Saved configurations store these keys
    const DictPtr<IInteger, IString> valueTypes = defaultConfig.getProperty(PROPERTY_NAME_DEC_VALUE_TYPE).getSelectionValues();
    const std::vector<std::pair<int, std::string>> expectedValueTypes{{0, "Auto"},
                                                                      {1, "Float64"},
                                                                      {2, "Int64"},
                                                                      {3, "UInt64"},
                                                                      {4, "String"}};
    ASSERT_EQ(valueTypes.getCount(), expectedValueTypes.size());
    for (const auto& [key, name] : expectedValueTypes)
    {
        ASSERT_TRUE(valueTypes.hasKey(key)) << key;
        EXPECT_EQ(valueTypes.get(key).toStdString(), name);
    }

    ASSERT_TRUE(defaultConfig.hasProperty(PROPERTY_NAME_DEC_TS_MODE));
    ASSERT_EQ(defaultConfig.getProperty(PROPERTY_NAME_DEC_TS_MODE).getValueType(), CoreType::ctInt);
    EXPECT_EQ(defaultConfig.getPropertyValue(PROPERTY_NAME_DEC_TS_MODE).asPtr<IInteger>(), static_cast<int>(DDSM::None));
    EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_DEC_TS_MODE).getVisible());

    ASSERT_TRUE(defaultConfig.hasProperty(PROPERTY_NAME_DEC_TS_NAME));
    ASSERT_EQ(defaultConfig.getProperty(PROPERTY_NAME_DEC_TS_NAME).getValueType(), CoreType::ctString);
    EXPECT_EQ(defaultConfig.getPropertyValue(PROPERTY_NAME_DEC_TS_NAME).asPtr<IString>().getLength(), 0u);
    EXPECT_FALSE(defaultConfig.getProperty(PROPERTY_NAME_DEC_TS_NAME).getVisible());

    ASSERT_TRUE(defaultConfig.hasProperty(PROPERTY_NAME_DEC_UNIT));
    ASSERT_EQ(defaultConfig.getProperty(PROPERTY_NAME_DEC_UNIT).getValueType(), CoreType::ctString);
    EXPECT_EQ(defaultConfig.getPropertyValue(PROPERTY_NAME_DEC_UNIT).asPtr<IString>().getLength(), 0u);
    EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_DEC_UNIT).getVisible());
}

TEST_F(MqttJsonDecoderFbTest, PropertyVisibility)
{
    daq::PropertyObjectPtr defaultConfig = MqttJsonDecoderFbImpl::CreateType().createDefaultConfig();

    {
        defaultConfig.setPropertyValue(PROPERTY_NAME_DEC_TS_MODE, static_cast<int>(DDSM::None));
        EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_DEC_VALUE_NAME).getVisible());
        EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_DEC_TS_MODE).getVisible());
        EXPECT_FALSE(defaultConfig.getProperty(PROPERTY_NAME_DEC_TS_NAME).getVisible());
        EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_DEC_UNIT).getVisible());
    }

    {
        defaultConfig.setPropertyValue(PROPERTY_NAME_DEC_TS_MODE, static_cast<int>(DDSM::ExtractFromMessage));
        EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_DEC_VALUE_NAME).getVisible());
        EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_DEC_TS_MODE).getVisible());
        EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_DEC_TS_NAME).getVisible());
        EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_DEC_UNIT).getVisible());
    }

    {
        defaultConfig.setPropertyValue(PROPERTY_NAME_DEC_TS_MODE, static_cast<int>(DDSM::ExternalTimestamp));
        EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_DEC_VALUE_NAME).getVisible());
        EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_DEC_TS_MODE).getVisible());
        EXPECT_FALSE(defaultConfig.getProperty(PROPERTY_NAME_DEC_TS_NAME).getVisible());
        EXPECT_TRUE(defaultConfig.getProperty(PROPERTY_NAME_DEC_UNIT).getVisible());
    }
}


TEST_F(MqttJsonDecoderFbTest, Config)
{
    StartUp();
    AddSubFb(buildTopicName());
    auto config = subMqttFb.getAvailableFunctionBlockTypes().get(JSON_DECODER_FB_NAME).createDefaultConfig();

    config.setPropertyValue(PROPERTY_NAME_DEC_VALUE_NAME, "value");
    config.setPropertyValue(PROPERTY_NAME_DEC_TS_MODE, static_cast<int>(DDSM::ExtractFromMessage));
    config.setPropertyValue(PROPERTY_NAME_DEC_TS_NAME, "timestamp");
    config.setPropertyValue(PROPERTY_NAME_DEC_UNIT, "ppm");

    daq::FunctionBlockPtr fb;
    ASSERT_NO_THROW(fb = subMqttFb.addFunctionBlock(JSON_DECODER_FB_NAME, config));
    EXPECT_EQ(fb.getSignals().getCount(), 1u);
    ASSERT_EQ(fb.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager()));
    EXPECT_NE(fb.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Waiting for data"), std::string::npos);
    const auto allProperties = fb.getAllProperties();
    ASSERT_EQ(allProperties.getCount(), config.getAllProperties().getCount());

    for (const auto& pror : config.getAllProperties())
    {
        const auto propName = pror.getName();
        ASSERT_TRUE(fb.hasProperty(propName));
        ASSERT_EQ(fb.getPropertyValue(propName), config.getPropertyValue(propName));
    }
}

TEST_F(MqttJsonDecoderFbTest, CreationWithDefaultConfig)
{
    StartUp();
    AddSubFb(buildTopicName());
    daq::FunctionBlockPtr fb;
    ASSERT_NO_THROW(fb = subMqttFb.addFunctionBlock(JSON_DECODER_FB_NAME));
    EXPECT_EQ(fb.getSignals().getCount(), 1u);
    EXPECT_EQ(fb.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Error", daqInstance.getContext().getTypeManager()));
    EXPECT_NE(fb.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Configuration is invalid"), std::string::npos);
}

TEST_F(MqttJsonDecoderFbTest, CreationWithPartialConfig)
{
    StartUp();
    AddSubFb(buildTopicName());
    {
        daq::FunctionBlockPtr fb;
        auto config = PropertyObject();
        config.addProperty(StringProperty(PROPERTY_NAME_DEC_VALUE_NAME, String("value")));
        ASSERT_NO_THROW(fb = subMqttFb.addFunctionBlock(JSON_DECODER_FB_NAME, config));

        EXPECT_EQ(fb.getSignals().getCount(), 1u);
        EXPECT_EQ(fb.getSignals(search::Any()).getCount(), 1u);
        EXPECT_EQ(fb.getStatusContainer().getStatus("ComponentStatus"),
                  Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager()));
        EXPECT_NE(fb.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Waiting for data"), std::string::npos);

        fb.setPropertyValue(PROPERTY_NAME_DEC_TS_MODE, static_cast<int>(DDSM::ExtractFromMessage));
        EXPECT_EQ(fb.getSignals().getCount(), 1u);
        EXPECT_EQ(fb.getSignals(search::Any()).getCount(), 2u);
        EXPECT_EQ(fb.getStatusContainer().getStatus("ComponentStatus"),
                  Enumeration("ComponentStatusType", "Error", daqInstance.getContext().getTypeManager()));
        EXPECT_NE(fb.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Configuration is invalid"), std::string::npos);

        fb.setPropertyValue(PROPERTY_NAME_DEC_TS_NAME, String("ts"));
        EXPECT_EQ(fb.getSignals().getCount(), 1u);
        EXPECT_EQ(fb.getSignals(search::Any()).getCount(), 2u);
        EXPECT_EQ(fb.getStatusContainer().getStatus("ComponentStatus"),
                  Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager()));
        EXPECT_NE(fb.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Waiting for data"), std::string::npos);

        subMqttFb.removeFunctionBlock(fb);
    }
    {
        daq::FunctionBlockPtr fb;
        ASSERT_NO_THROW(fb = subMqttFb.addFunctionBlock(JSON_DECODER_FB_NAME));

        fb.setPropertyValue(PROPERTY_NAME_DEC_TS_MODE, static_cast<int>(DDSM::ExtractFromMessage));
        fb.setPropertyValue(PROPERTY_NAME_DEC_TS_NAME, String("ts"));

        EXPECT_EQ(fb.getSignals().getCount(), 1u);
        EXPECT_EQ(fb.getSignals(search::Any()).getCount(), 2u);
        EXPECT_EQ(fb.getStatusContainer().getStatus("ComponentStatus"),
                  Enumeration("ComponentStatusType", "Error", daqInstance.getContext().getTypeManager()));
        EXPECT_NE(fb.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Configuration is invalid"), std::string::npos);

        fb.setPropertyValue(PROPERTY_NAME_DEC_VALUE_NAME, String("value"));
        EXPECT_EQ(fb.getSignals().getCount(), 1u);
        EXPECT_EQ(fb.getSignals(search::Any()).getCount(), 2u);
        EXPECT_EQ(fb.getStatusContainer().getStatus("ComponentStatus"),
                  Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager()));
        EXPECT_NE(fb.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Waiting for data"), std::string::npos);

        subMqttFb.removeFunctionBlock(fb);
    }
}

TEST_P(MqttJsonFbDoubleDataPTest, DataTransferOneSignalDouble)
{
    const auto dataToSend = GetParam();
    auto dataToReceive = transferData(dataToSend, VALID_JSON_DATA_0);
    ASSERT_EQ(dataToSend.size(), dataToReceive.size());
    ASSERT_TRUE(compareData(dataToSend, dataToReceive));
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

TEST_P(MqttJsonFbDoubleDataPTest, DataTransferOneSignalDoubleWithoutDomain)
{
    const auto dataToSend = GetParam();
    auto dataToReceive = transferDataWithoutDomain(dataToSend, VALID_JSON_DATA_1);
    ASSERT_EQ(dataToSend.size(), dataToReceive.size());
    ASSERT_TRUE(compareData(dataToSend, dataToReceive));
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

TEST_P(MqttJsonFbDoubleDataPTest, DataTransferOneSignalDoubleWithSystemTime)
{
    const auto dataToSend = GetParam();
    std::vector<uint64_t> timePoints;
    auto dataToReceive = transferDataWithSystemTime(dataToSend, VALID_JSON_DATA_1, timePoints);
    ASSERT_EQ(dataToSend.size(), dataToReceive.size());
    ASSERT_TRUE(compareData(dataToSend, dataToReceive, false));

    ASSERT_EQ(dataToSend.size() + 1, timePoints.size());

    for (size_t i = 0; i < dataToReceive.size(); ++i)
    {
        EXPECT_GE(dataToReceive[i].second, timePoints[i]);
        EXPECT_LE(dataToReceive[i].second, timePoints[i + 1]);
    }

    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

INSTANTIATE_TEST_SUITE_P(DataTransferOneSignalDouble,
                         MqttJsonFbDoubleDataPTest,
                         ::testing::Values(DATA_DOUBLE_INT_0, DATA_DOUBLE_INT_1, DATA_DOUBLE_INT_2));

TEST_F(MqttJsonDecoderFbTest, DataTransferOneSignalDoubleArray)
{
    std::vector<std::pair<std::vector<double>, std::vector<uint64_t>>> dataToSend;
    merge(DATA_DOUBLE_INT_0, dataToSend);
    merge(DATA_DOUBLE_INT_1, dataToSend);
    merge(DATA_DOUBLE_INT_2, dataToSend);

    auto dataToReceive = transferData(dataToSend, VALID_JSON_DATA_0);
    ASSERT_EQ(dataToSend.size(), dataToReceive.size());
    ASSERT_TRUE(compareData(dataToSend, dataToReceive));
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

TEST_F(MqttJsonDecoderFbTest, DataTransferOneSignalDoubleArrayWithoutDomain)
{
    std::vector<std::pair<std::vector<double>, std::vector<uint64_t>>> dataToSend;
    merge(DATA_DOUBLE_INT_0, dataToSend);
    merge(DATA_DOUBLE_INT_1, dataToSend);
    merge(DATA_DOUBLE_INT_2, dataToSend);

    auto dataToReceive = transferDataWithoutDomain(dataToSend, VALID_JSON_DATA_1);
    ASSERT_EQ(dataToSend.size(), dataToReceive.size());
    ASSERT_TRUE(compareData(dataToSend, dataToReceive));
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

TEST_F(MqttJsonDecoderFbTest, DataTransferOneSignalIntArray)
{
    std::vector<std::pair<std::vector<int64_t>, std::vector<uint64_t>>> dataToSend;
    merge(DATA_INT_INT_0, dataToSend);
    merge(DATA_INT_INT_1, dataToSend);
    merge(DATA_INT_INT_2, dataToSend);

    auto dataToReceive = transferData(dataToSend, VALID_JSON_DATA_0);
    ASSERT_EQ(dataToSend.size(), dataToReceive.size());
    ASSERT_TRUE(compareData(dataToSend, dataToReceive));
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

TEST_F(MqttJsonDecoderFbTest, DataTransferOneSignalIntArrayWithoutDomain)
{
    std::vector<std::pair<std::vector<int64_t>, std::vector<uint64_t>>> dataToSend;
    merge(DATA_INT_INT_0, dataToSend);
    merge(DATA_INT_INT_1, dataToSend);
    merge(DATA_INT_INT_2, dataToSend);

    auto dataToReceive = transferDataWithoutDomain(dataToSend, VALID_JSON_DATA_1);
    ASSERT_EQ(dataToSend.size(), dataToReceive.size());
    ASSERT_TRUE(compareData(dataToSend, dataToReceive));
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

TEST_F(MqttJsonDecoderFbTest, DataTransferMixedNumericArray)
{
    // An array which mixes integers and doubles has to be promoted to a double array
    const std::string json = R"json({"value": [1, 2.5, 3, -4.25], "ts": [1761567115, 1761567116, 1761567117, 1761567118]})json";
    const std::vector<double> expectedValues{1.0, 2.5, 3.0, -4.25};
    const std::vector<uint64_t> expectedTs{1761567115000000ull, 1761567116000000ull, 1761567117000000ull, 1761567118000000ull};

    auto dataToReceive =
        transferRawMessage<std::pair<std::vector<double>, std::vector<uint64_t>>>(json, "value", DDSM::ExtractFromMessage, "ts");

    ASSERT_EQ(dataToReceive.size(), 1u);
    EXPECT_TRUE(equal(dataToReceive[0].first, expectedValues));
    EXPECT_EQ(dataToReceive[0].second, expectedTs);
    EXPECT_EQ(getSignals()[0].getDescriptor().getSampleType(), SampleType::Float64);
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
}

TEST_F(MqttJsonDecoderFbTest, DataTransferMixedNumericArrayDoubleFirst)
{
    // The type of the array must not depend on the type of its first element
    const std::string json = R"json({"value": [2.5, 1, 3, 4]})json";
    const std::vector<double> expectedValues{2.5, 1.0, 3.0, 4.0};

    auto dataToReceive = transferRawMessage<std::vector<double>>(json, "value", DDSM::None);

    ASSERT_EQ(dataToReceive.size(), 1u);
    EXPECT_TRUE(equal(dataToReceive[0], expectedValues));
    EXPECT_EQ(getSignals()[0].getDescriptor().getSampleType(), SampleType::Float64);
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
}

TEST_F(MqttJsonDecoderFbTest, DataTransferIntArrayIsNotPromoted)
{
    // An array of integers stays an integer array
    const std::string json = R"json({"value": [1, -2, 3]})json";
    const std::vector<int64_t> expectedValues{1, -2, 3};

    auto dataToReceive = transferRawMessage<std::vector<int64_t>>(json, "value", DDSM::None);

    ASSERT_EQ(dataToReceive.size(), 1u);
    EXPECT_TRUE(equal(dataToReceive[0], expectedValues));
    EXPECT_EQ(getSignals()[0].getDescriptor().getSampleType(), SampleType::Int64);
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
}

TEST_F(MqttJsonDecoderFbTest, DataTransferMixedIncompatibleArray)
{
    // Mixing numbers with other types is still not supported
    const std::string json = R"json({"value": [1, "two", 3.5]})json";

    auto dataToReceive = transferRawMessage<std::vector<double>>(json, "value", DDSM::None);

    ASSERT_EQ(dataToReceive.size(), 0u);
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Error", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Unsupported or mixed value types"),
              std::string::npos);
}

TEST_P(MqttJsonFbAcceptedValuePTest, ValueIsDecodedAsTheValueType)
{
    const auto& param = GetParam();
    const auto topic = buildTopicName();
    CreateTypedDecoderFb(topic, "value", param.valueType);
    auto reader = daq::PacketReader(getSignals()[0]);

    std::visit(
        [&](const auto& expected)
        {
            using T = typename std::decay_t<decltype(expected)>::value_type;
            // Every string is sent in a packet of its own
            const size_t expectedPackets = std::is_same_v<T, std::string> ? expected.size() : 1;

            sendMessage(topic, param.json);
            const auto packets = readPackets(reader, expectedPackets);
            ASSERT_TRUE(waitForDecoderStatusMessage("Parsing succeeded")) << decoderStatusMessage();

            std::vector<T> values;
            for (const auto& packet : packets)
            {
                if (packet.getType() != PacketType::Data)
                    continue;
                const auto dataPacket = packet.asPtr<IDataPacket>();
                EXPECT_EQ(dataPacket.getDataDescriptor().getSampleType(), SampleTypeFromType<T>::SampleType);
                const auto packetValues = valuesOf<T>(dataPacket);
                values.insert(values.end(), packetValues.begin(), packetValues.end());
            }
            EXPECT_EQ(values, expected);
        },
        param.expected);
}

INSTANTIATE_TEST_SUITE_P(
    ValueType,
    MqttJsonFbAcceptedValuePTest,
    ::testing::Values(
        AcceptedValue{DVT::Float64, R"({"value": 21})", std::vector<double>{21.0}},
        AcceptedValue{DVT::Float64, R"({"value": 21.5})", std::vector<double>{21.5}},
        AcceptedValue{DVT::Float64, R"({"value": [1, 2.5, -3]})", std::vector<double>{1.0, 2.5, -3.0}},
        AcceptedValue{DVT::Float64, R"({"value": 18446744073709551615})", std::vector<double>{18446744073709551615.0}},
        AcceptedValue{DVT::Int64, R"({"value": 21})", std::vector<int64_t>{21}},
        AcceptedValue{DVT::Int64, R"({"value": 22.0})", std::vector<int64_t>{22}},
        AcceptedValue{DVT::Int64, R"({"value": [1, 2.0, -3]})", std::vector<int64_t>{1, 2, -3}},
        AcceptedValue{DVT::Int64,
                      R"({"value": [-9223372036854775808, 9223372036854775807]})",
                      std::vector<int64_t>{std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max()}},
        AcceptedValue{DVT::UInt64, R"({"value": 18446744073709551615})", std::vector<uint64_t>{std::numeric_limits<uint64_t>::max()}},
        AcceptedValue{DVT::UInt64, R"({"value": 22.0})", std::vector<uint64_t>{22}},
        AcceptedValue{DVT::UInt64, R"({"value": [0, 1, 9223372036854775808]})", std::vector<uint64_t>{0, 1, 9223372036854775808ull}},
        AcceptedValue{DVT::String, R"({"value": "abc"})", std::vector<std::string>{"abc"}},
        AcceptedValue{DVT::String, R"({"value": ["a", "b"]})", std::vector<std::string>{"a", "b"}}));

TEST_P(MqttJsonFbRejectedValuePTest, ValueWhichDoesNotFitIsAParsingError)
{
    const auto& param = GetParam();
    const auto topic = buildTopicName();
    CreateTypedDecoderFb(topic, "value", param.valueType);
    auto reader = daq::PacketReader(getSignals()[0]);
    const auto sampleType = getSignals()[0].getDescriptor().getSampleType();

    sendMessage(topic, param.json);
    ASSERT_TRUE(waitForDecoderStatusMessage("Parsing failed")) << decoderStatusMessage();

    EXPECT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Error", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderStatusMessage().find(param.error), std::string::npos) << decoderStatusMessage();
    for (const auto& packet : readPackets(reader, 0))
        EXPECT_NE(packet.getType(), PacketType::Data);
    EXPECT_EQ(getSignals()[0].getDescriptor().getSampleType(), sampleType);
}

INSTANTIATE_TEST_SUITE_P(
    ValueType,
    MqttJsonFbRejectedValuePTest,
    ::testing::Values(
        RejectedValue{DVT::Float64, R"({"value": "abc"})", R"('value' holds "abc", which is not a valid Float64 value)"},
        RejectedValue{DVT::Float64, R"({"value": [1, "two"]})", R"('value[1]' holds "two", which is not a valid Float64 value)"},
        RejectedValue{DVT::Float64, R"({"value": null})", "'value' holds null, which is not a valid Float64 value"},
        RejectedValue{DVT::Int64, R"({"value": 2.5})", "'value' holds 2.5, which is not a valid Int64 value"},
        RejectedValue{DVT::Int64, R"({"value": [1, 2.5, 3]})", "'value[1]' holds 2.5, which is not a valid Int64 value"},
        RejectedValue{DVT::Int64, R"({"value": 9223372036854775808})", "'value' holds 9223372036854775808, which is not a valid Int64 value"},
        RejectedValue{DVT::Int64, R"({"value": 9.3e18})", "which is not a valid Int64 value"},
        RejectedValue{DVT::Int64, R"({"value": "21"})", R"('value' holds "21", which is not a valid Int64 value)"},
        RejectedValue{DVT::UInt64, R"({"value": -1})", "'value' holds -1, which is not a valid UInt64 value"},
        RejectedValue{DVT::UInt64, R"({"value": 2.5})", "'value' holds 2.5, which is not a valid UInt64 value"},
        RejectedValue{DVT::UInt64, R"({"value": 2e19})", "which is not a valid UInt64 value"},
        RejectedValue{DVT::String, R"({"value": 21})", "'value' holds 21, which is not a valid String value"},
        RejectedValue{DVT::String, R"({"value": ["a", 1]})", "'value[1]' holds 1, which is not a valid String value"},
        RejectedValue{DVT::String, R"({"value": []})", "Value field is an array but it is empty"}));

INSTANTIATE_TEST_SUITE_P(
    AutoValueType,
    MqttJsonFbAcceptedValuePTest,
    ::testing::Values(
        AcceptedValue{DVT::Auto, R"({"value": 9223372036854775807})", std::vector<int64_t>{std::numeric_limits<int64_t>::max()}},
        AcceptedValue{DVT::Auto, R"({"value": [-1, 9223372036854775807]})", std::vector<int64_t>{-1, std::numeric_limits<int64_t>::max()}},
        // A double makes it a double array, which any number fits into
        AcceptedValue{DVT::Auto, R"({"value": [1.5, 9223372036854775808]})", std::vector<double>{1.5, 9223372036854775808.0}}));

INSTANTIATE_TEST_SUITE_P(AutoValueType,
                         MqttJsonFbRejectedValuePTest,
                         ::testing::Values(RejectedValue{DVT::Auto,
                                                         R"({"value": 18446744073709551615})",
                                                         "'value' holds 18446744073709551615, which is not a valid Int64 value"},
                                           RejectedValue{DVT::Auto,
                                                         R"({"value": [1, 9223372036854775808]})",
                                                         "'value[1]' holds 9223372036854775808, which is not a valid Int64 value"},
                                           RejectedValue{DVT::Auto,
                                                         R"({"value": [-1, 9223372036854775808]})",
                                                         "'value[1]' holds 9223372036854775808, which is not a valid Int64 value"}));

TEST_P(MqttJsonFbRejectedTimestampPTest, InvalidTimestampIsAParsingError)
{
    const auto& [json, error] = GetParam();
    const auto topic = buildTopicName();
    CreateDecoderFB(topic, "value", DDSM::ExtractFromMessage, "ts");
    auto reader = daq::PacketReader(getSignals()[0]);

    sendMessage(topic, json);
    ASSERT_TRUE(waitForDecoderStatusMessage("Parsing failed")) << decoderStatusMessage();

    EXPECT_NE(decoderStatusMessage().find(error), std::string::npos) << decoderStatusMessage();
    for (const auto& packet : readPackets(reader, 0))
        EXPECT_NE(packet.getType(), PacketType::Data);
}

INSTANTIATE_TEST_SUITE_P(
    Timestamp,
    MqttJsonFbRejectedTimestampPTest,
    ::testing::Values(std::pair{R"({"value": 1, "ts": -5})", "'ts' holds -5, which is not a valid UInt64 value"},
                      std::pair{R"({"value": [1, 2], "ts": [1761567115, -5]})", "'ts[1]' holds -5, which is not a valid UInt64 value"},
                      std::pair{R"({"value": [1, 2], "ts": [1761567115, "2025-10-08 20:35:43"]})", "Timestamp value type is not supported"},
                      std::pair{R"({"value": 1, "ts": 1761567115.5})", "Timestamp value type is not supported"},
                      std::pair{R"({"value": 1, "ts": true})", "Timestamp value type is not supported"},
                      std::pair{R"({"value": [1], "ts": []})", "Timestamp field is an array but it is empty"}));

TEST_P(MqttJsonFbParsingErrorPTest, StatusNamesOnlyTheActualProblem)
{
    const auto& param = GetParam();
    const auto topic = buildTopicName();
    const std::string tsF = param.mode == DDSM::ExtractFromMessage ? "ts" : "";
    CreateTypedDecoderFb(topic, "value", param.valueType, param.mode, tsF);

    sendMessage(topic, param.json);
    ASSERT_TRUE(waitForDecoderStatusMessage("Parsing failed")) << decoderStatusMessage();
    EXPECT_EQ(decoderStatusMessage(), param.statusMessage);
}

INSTANTIATE_TEST_SUITE_P(
    Validation,
    MqttJsonFbParsingErrorPTest,
    ::testing::Values(
        ParsingError{DVT::Int64,
                     DDSM::ExternalTimestamp,
                     R"({"value": 191.9})",
                     "Parsing failed: 'value' holds 191.9, which is not a valid Int64 value. "},
        ParsingError{DVT::Int64,
                     DDSM::ExtractFromMessage,
                     R"({"value": 2.5, "ts": 1761567115})",
                     "Parsing failed: 'value' holds 2.5, which is not a valid Int64 value. "},
        ParsingError{DVT::Auto,
                     DDSM::ExtractFromMessage,
                     R"({"value": 1, "ts": -5})",
                     "Parsing failed: 'ts' holds -5, which is not a valid UInt64 value. "},
        ParsingError{DVT::Auto,
                     DDSM::ExternalTimestamp,
                     R"({"other": 1})",
                     "Parsing failed: Not all required fields are present in the JSON message. Couldn't extract value field "
                     "(\"value\") from the JSON message. "},
        ParsingError{DVT::Auto,
                     DDSM::ExtractFromMessage,
                     R"({"value": 1})",
                     "Parsing failed: Not all required fields are present in the JSON message. Couldn't extract timestamp field "
                     "(\"ts\") from the JSON message. "},
        ParsingError{DVT::Auto,
                     DDSM::ExternalTimestamp,
                     R"({"value": [1, 2]})",
                     "Parsing failed: System time mode doesn't support arrays of values. "},
        ParsingError{DVT::Auto,
                     DDSM::ExtractFromMessage,
                     R"({"value": [1, 2], "ts": [1761567115]})",
                     "Parsing failed: Timestamp and value array sizes do not match. "}));

TEST_F(MqttJsonDecoderFbTest, FixedValueTypeKeepsTheDescriptorWhenWholeNumbersAndFractionsAlternate)
{
    const auto topic = buildTopicName();
    CreateTypedDecoderFb(topic, "value", DVT::Float64);
    auto reader = daq::PacketReader(getSignals()[0]);

    for (const auto* json : {R"({"value": 21})", R"({"value": 21.5})", R"({"value": 22})"})
        sendMessage(topic, json);
    const auto packets = readPackets(reader, 3);
    ASSERT_TRUE(waitForDecoderStatusMessage("Parsing succeeded")) << decoderStatusMessage();

    // The event packet the reader starts with is the only one: the descriptor never changes
    ASSERT_EQ(packets.size(), 4u);
    ASSERT_EQ(packets[0].getType(), PacketType::Event);
    EXPECT_EQ(sampleTypeOf(packets[0]), SampleType::Float64);

    std::vector<double> values;
    for (size_t i = 1; i < packets.size(); ++i)
    {
        ASSERT_EQ(packets[i].getType(), PacketType::Data);
        values.push_back(valuesOf<double>(packets[i].asPtr<IDataPacket>())[0]);
    }
    EXPECT_EQ(values, (std::vector<double>{21.0, 21.5, 22.0}));
}

TEST_F(MqttJsonDecoderFbTest, DefaultValueTypeIsFloat64)
{
    const auto topic = buildTopicName();
    CreateJsonFb(topic);
    auto config = subMqttFb.getAvailableFunctionBlockTypes().get(JSON_DECODER_FB_NAME).createDefaultConfig();
    config.setPropertyValue(PROPERTY_NAME_DEC_VALUE_NAME, "value");
    decoderObj = subMqttFb.addFunctionBlock(JSON_DECODER_FB_NAME, config);
    EXPECT_EQ(getSignals()[0].getDescriptor().getSampleType(), SampleType::Float64);

    auto reader = daq::PacketReader(getSignals()[0]);
    sendMessage(topic, R"({"value": 21})");
    const auto packets = readPackets(reader, 1);
    ASSERT_TRUE(waitForDecoderStatusMessage("Parsing succeeded")) << decoderStatusMessage();

    ASSERT_EQ(packets.size(), 2u);
    ASSERT_EQ(packets[1].getType(), PacketType::Data);
    EXPECT_EQ(valuesOf<double>(packets[1].asPtr<IDataPacket>()), std::vector<double>{21.0});
}

TEST_F(MqttJsonDecoderFbTest, FixedValueTypeSetsTheSampleTypeBeforeAnyMessage)
{
    const std::vector<std::pair<DVT, SampleType>> cases{{DVT::Auto, SampleType::Undefined},
                                                        {DVT::Float64, SampleType::Float64},
                                                        {DVT::Int64, SampleType::Int64},
                                                        {DVT::UInt64, SampleType::UInt64},
                                                        {DVT::String, SampleType::String}};
    for (const auto& [valueType, sampleType] : cases)
    {
        CreateTypedDecoderFb(buildTopicName(), "value", valueType);
        EXPECT_EQ(getSignals()[0].getDescriptor().getSampleType(), sampleType)
            << mqtt::MqttDataWrapper::ValueTypeNames.get(static_cast<int>(valueType)).toStdString();
    }
}

TEST_F(MqttJsonDecoderFbTest, ChangingTheValueTypeUpdatesTheSampleType)
{
    const auto topic = buildTopicName();
    CreateTypedDecoderFb(topic, "value", DVT::Float64);
    const auto signal = getSignals()[0];

    decoderObj.setPropertyValue(PROPERTY_NAME_DEC_VALUE_TYPE, static_cast<int>(DVT::Int64));
    EXPECT_EQ(signal.getDescriptor().getSampleType(), SampleType::Int64);

    // Auto keeps the current sample type until a message shows another one
    decoderObj.setPropertyValue(PROPERTY_NAME_DEC_VALUE_TYPE, static_cast<int>(DVT::Auto));
    EXPECT_EQ(signal.getDescriptor().getSampleType(), SampleType::Int64);

    decoderObj.setPropertyValue(PROPERTY_NAME_DEC_VALUE_TYPE, static_cast<int>(DVT::UInt64));
    EXPECT_EQ(signal.getDescriptor().getSampleType(), SampleType::UInt64);

    decoderObj.setPropertyValue(PROPERTY_NAME_DEC_UNIT, "V");
    EXPECT_EQ(signal.getDescriptor().getSampleType(), SampleType::UInt64);
    EXPECT_EQ(signal.getDescriptor().getUnit().getSymbol().toStdString(), "V");

    // The new value type applies to the messages as well
    sendMessage(topic, R"({"value": -1})");
    ASSERT_TRUE(waitForDecoderStatusMessage("Parsing failed")) << decoderStatusMessage();
    EXPECT_NE(decoderStatusMessage().find("not a valid UInt64 value"), std::string::npos) << decoderStatusMessage();
}

TEST_F(MqttJsonDecoderFbTest, RejectedValueKeepsTheDescriptorForTheNextMessage)
{
    const auto topic = buildTopicName();
    CreateTypedDecoderFb(topic, "value", DVT::Int64);
    auto reader = daq::PacketReader(getSignals()[0]);

    sendMessage(topic, R"({"value": 2.5})");
    ASSERT_TRUE(waitForDecoderStatusMessage("Parsing failed")) << decoderStatusMessage();

    sendMessage(topic, R"({"value": 3})");
    const auto packets = readPackets(reader, 1);
    ASSERT_TRUE(waitForDecoderStatusMessage("Parsing succeeded")) << decoderStatusMessage();

    ASSERT_EQ(packets.size(), 2u);
    ASSERT_EQ(packets[0].getType(), PacketType::Event);
    EXPECT_EQ(sampleTypeOf(packets[0]), SampleType::Int64);
    ASSERT_EQ(packets[1].getType(), PacketType::Data);
    EXPECT_EQ(valuesOf<int64_t>(packets[1].asPtr<IDataPacket>()), std::vector<int64_t>{3});
}

TEST_F(MqttJsonDecoderFbTest, DataTransferOneSignalDoubleArrayDomainString)
{
    std::vector<std::pair<std::vector<double>, std::vector<std::string>>> dataToSend;
    merge(DATA_DOUBLE_STR_0, dataToSend);
    merge(DATA_DOUBLE_STR_1, dataToSend);
    merge(DATA_DOUBLE_STR_2, dataToSend);

    auto dataToReceive = transferData<>(dataToSend, VALID_JSON_DATA_0);
    ASSERT_EQ(dataToSend.size(), dataToReceive.size());
    ASSERT_TRUE(compareData(dataToSend, dataToReceive));
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

TEST_P(MqttJsonFbIntDataPTest, DataTransferOneSignalInt)
{
    const auto dataToSend = GetParam();
    auto dataToReceive = transferData(dataToSend, VALID_JSON_DATA_0);
    ASSERT_EQ(dataToSend.size(), dataToReceive.size());
    ASSERT_TRUE(compareData(dataToSend, dataToReceive));
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

TEST_P(MqttJsonFbIntDataPTest, DataTransferOneSignalIntWithoutDomain)
{
    const auto dataToSend = GetParam();
    auto dataToReceive = transferDataWithoutDomain(dataToSend, VALID_JSON_DATA_1);
    ASSERT_EQ(dataToSend.size(), dataToReceive.size());
    ASSERT_TRUE(compareData(dataToSend, dataToReceive));
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

INSTANTIATE_TEST_SUITE_P(DataTransferOneSignalInt,
                         MqttJsonFbIntDataPTest,
                         ::testing::Values(DATA_INT_INT_0, DATA_INT_INT_1, DATA_INT_INT_2));

TEST_P(MqttJsonFbStringDataPTest, DataTransferOneSignalString)
{
    const auto dataToSend = GetParam();
    auto dataToReceive = transferData(dataToSend, VALID_JSON_DATA_0);
    ASSERT_EQ(dataToSend.size(), dataToReceive.size());
    ASSERT_TRUE(compareData(dataToSend, dataToReceive));
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

TEST_P(MqttJsonFbStringDataPTest, DataTransferOneSignalStringWithoutDomain)
{
    const auto dataToSend = GetParam();
    auto dataToReceive = transferDataWithoutDomain(dataToSend, VALID_JSON_DATA_1);
    ASSERT_EQ(dataToSend.size(), dataToReceive.size());
    ASSERT_TRUE(compareData(dataToSend, dataToReceive));
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

INSTANTIATE_TEST_SUITE_P(DataTransferOneSignalString,
                         MqttJsonFbStringDataPTest,
                         ::testing::Values(DATA_STR_INT_0, DATA_STR_INT_1));

TEST_P(MqttJsonFbStringTsPTest, DataTransferOneSignalIntDomainString)
{
    const auto dataToSend = GetParam();
    auto dataToReceive = transferData(dataToSend, VALID_JSON_DATA_0);
    ASSERT_EQ(dataToSend.size(), dataToReceive.size());
    ASSERT_TRUE(compareData(dataToSend, dataToReceive));
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

INSTANTIATE_TEST_SUITE_P(DataTransferOneSignalInt,
                         MqttJsonFbStringTsPTest,
                         ::testing::Values(DATA_DOUBLE_STR_0, DATA_DOUBLE_STR_1, DATA_DOUBLE_STR_2));

TEST_F(MqttJsonDecoderFbTest, DataTransferSeveralSignals)
{
    const auto msgTemplate = VALID_JSON_DATA_2;
    const std::string valueF0 = extractFieldName(msgTemplate, "<placeholder_temperature>");
    const std::string valueF1 = extractFieldName(msgTemplate, "<placeholder_humi>");
    const std::string valueF2 = extractFieldName(msgTemplate, "<placeholder_pr>");
    const std::string tsF = extractFieldName(msgTemplate, "<placeholder_ts>");
    const auto topic = buildTopicName();

    DaqInstanceInit();
    auto clientFb0 = DaqAddMqttDevice("127.0.0.1", DEFAULT_PORT);
    auto jsonFb0 = AddSubFb(topic);
    auto decoderFb0 = AddDecoderFb(valueF0, DDSM::ExtractFromMessage, tsF);
    auto decoderFb1 = AddDecoderFb(valueF1, DDSM::ExtractFromMessage, tsF);
    auto decoderFb2 = AddDecoderFb(valueF2, DDSM::None, "");

    auto signalList = List<ISignal>();
    signalList.pushBack(decoderFb0.getSignals()[0]);
    signalList.pushBack(decoderFb1.getSignals()[0]);
    signalList.pushBack(decoderFb2.getSignals()[0]);

    std::vector<std::pair<PacketReaderPtr, SignalPtr>> readers;

    for (const auto& signal : signalList)
    {
        readers.emplace_back(std::pair<PacketReaderPtr, SignalPtr>(daq::PacketReader(signal), signal));
    }

    for (size_t cnt = 0; cnt < DATA_DOUBLE_INT_0.size(); ++cnt)
    {
        auto str = VALID_JSON_DATA_2;
        str = replacePlaceholder(str, "<placeholder_ts>", DATA_DOUBLE_INT_0[cnt].second);
        str = replacePlaceholder(str, "<placeholder_temperature>", DATA_DOUBLE_INT_0[cnt].first);
        str = replacePlaceholder(str, "<placeholder_humi>", DATA_DOUBLE_INT_1[cnt].first);
        str = replacePlaceholder(str, "<placeholder_pr>", DATA_DOUBLE_INT_2[cnt].first);
        onSignalsMessage({topic, std::vector<uint8_t>(str.begin(), str.end()), 1, 0});
    }

    std::vector<std::vector<std::pair<double, uint64_t>>> dataToReceive(readers.size());
    for (size_t i = 0; i < readers.size(); ++i)
    {
        auto& [reader, signal] = readers[i];
        dataToReceive[i] = read<std::pair<double, uint64_t>>(reader, signal, 1000);
    }
    EXPECT_EQ(DATA_DOUBLE_INT_0.size(), dataToReceive[0].size());
    EXPECT_TRUE(compareData(DATA_DOUBLE_INT_0, dataToReceive[0]));
    ASSERT_EQ(decoderFb0.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager()));
    EXPECT_NE(decoderFb0.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);

    EXPECT_EQ(DATA_DOUBLE_INT_1.size(), dataToReceive[1].size());
    EXPECT_TRUE(compareData(DATA_DOUBLE_INT_1, dataToReceive[1]));
    ASSERT_EQ(decoderFb1.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager()));
    EXPECT_NE(decoderFb1.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);

    EXPECT_EQ(DATA_DOUBLE_INT_2.size(), dataToReceive[2].size());
    EXPECT_TRUE(compareData(DATA_DOUBLE_INT_2, dataToReceive[2], false));
    ASSERT_EQ(decoderFb2.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager()));
    EXPECT_NE(decoderFb2.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);

}

TEST_F(MqttJsonDecoderFbTest, DataTransferMissingFieldOneSignal)
{
    const auto topic = buildTopicName();
    std::string valueF = extractFieldName(VALID_JSON_DATA_1, "<placeholder_value>");
    std::string tsF = "ts";
    CreateDecoderFB(topic, valueF, DDSM::ExtractFromMessage, tsF);

    auto signal = getSignals()[0];
    auto reader = daq::PacketReader(signal);

    for (size_t cnt = 0; cnt < DATA_DOUBLE_INT_0.size(); ++cnt)
    {
        auto str = VALID_JSON_DATA_1;
        str = replacePlaceholder(str, "<placeholder_value>", DATA_DOUBLE_INT_0[cnt].first);
        onSignalsMessage({topic, std::vector<uint8_t>(str.begin(), str.end()), 1, 0});
    }
    std::vector<std::pair<double, uint64_t>> dataToReceive = read<std::pair<double, uint64_t>>(reader, signal, 1000);
    ASSERT_EQ(dataToReceive.size(), 0);
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Error", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing failed"), std::string::npos);
}

TEST_F(MqttJsonDecoderFbTest, DataTransferMissingFieldSeveralSignals)
{
    const auto msgTemplate = VALID_JSON_DATA_2;
    const std::string valueF0 = extractFieldName(msgTemplate, "<placeholder_temperature>");
    const std::string valueF1 = extractFieldName(msgTemplate, "<placeholder_humi>");
    const std::string valueF2 = extractFieldName(msgTemplate, "<placeholder_pr>");
    const std::string tsF = extractFieldName(msgTemplate, "<placeholder_ts>");
    const auto topic = buildTopicName();

    DaqInstanceInit();
    auto clientFb0 = DaqAddMqttDevice("127.0.0.1", DEFAULT_PORT);
    auto jsonFb0 = AddSubFb(topic);
    auto decoderFb0 = AddDecoderFb(valueF0, DDSM::ExtractFromMessage, tsF);
    auto decoderFb1 = AddDecoderFb(valueF1, DDSM::ExtractFromMessage, tsF);
    auto decoderFb2 = AddDecoderFb(valueF2, DDSM::None, "");

    auto signalList = List<ISignal>();
    signalList.pushBack(decoderFb0.getSignals()[0]);
    signalList.pushBack(decoderFb1.getSignals()[0]);
    signalList.pushBack(decoderFb2.getSignals()[0]);

    std::vector<std::pair<PacketReaderPtr, SignalPtr>> readers;

    for (const auto& signal : signalList)
    {
        readers.emplace_back(std::pair<PacketReaderPtr, SignalPtr>(daq::PacketReader(signal), signal));
    }

    for (size_t cnt = 0; cnt < DATA_DOUBLE_INT_0.size(); ++cnt)
    {
        auto str = MISSING_FIELD_JSON_DATA_2;
        str = replacePlaceholder(str, "<placeholder_ts>", DATA_DOUBLE_INT_0[cnt].second);
        str = replacePlaceholder(str, "<placeholder_temperature>", DATA_DOUBLE_INT_0[cnt].first);
        str = replacePlaceholder(str, "<placeholder_pr>", DATA_DOUBLE_INT_2[cnt].first);
        onSignalsMessage({topic, std::vector<uint8_t>(str.begin(), str.end()), 1, 0});
    }

    std::vector<std::vector<std::pair<double, uint64_t>>> dataToReceive(readers.size());
    for (size_t i = 0; i < readers.size(); ++i)
    {
        auto& [reader, signal] = readers[i];
        dataToReceive[i] = read<std::pair<double, uint64_t>>(reader, signal, 1000);
    }
    EXPECT_EQ(DATA_DOUBLE_INT_0.size(), dataToReceive[0].size());
    EXPECT_TRUE(compareData(DATA_DOUBLE_INT_0, dataToReceive[0]));
    ASSERT_EQ(decoderFb0.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager()));
    EXPECT_NE(decoderFb0.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);

    EXPECT_EQ(0u, dataToReceive[1].size());
    ASSERT_EQ(decoderFb1.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Error", daqInstance.getContext().getTypeManager()));
    EXPECT_NE(decoderFb1.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing failed"), std::string::npos);

    EXPECT_EQ(DATA_DOUBLE_INT_2.size(), dataToReceive[2].size());
    EXPECT_TRUE(compareData(DATA_DOUBLE_INT_2, dataToReceive[2], false));
    ASSERT_EQ(decoderFb2.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager()));
    EXPECT_NE(decoderFb2.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

TEST_F(MqttJsonFbCommunicationTest, FullDataTransfer)
{
    StartUp("127.0.0.1", DEFAULT_PORT);
    const std::string topic = buildTopicName();
    const auto msgTemplate = VALID_JSON_DATA_0;
    const std::string valueF = extractFieldName(msgTemplate, "<placeholder_value>");
    const std::string tsF = extractFieldName(msgTemplate, "<placeholder_ts>");
    AddSubFb(topic);
    AddDecoderFb(valueF, DDSM::ExtractFromMessage, tsF);

    const auto result = processTransfer("127.0.0.1", DEFAULT_PORT, topic, DATA_DOUBLE_INT_0, decoderObj.getSignals()[0]);

    ASSERT_FALSE(result.mqttFbProblem);
    ASSERT_FALSE(result.publishingProblem);
    EXPECT_EQ(DATA_DOUBLE_INT_0.size(), result.dataReceived.size());
    ASSERT_TRUE(compareData(DATA_DOUBLE_INT_0, result.dataReceived));
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

TEST_F(MqttJsonFbCommunicationTest, DISABLED_FullDataTransferFor2MqttFbs)
{
    const auto msgTemplate = VALID_JSON_DATA_0;
    const std::string valueF = extractFieldName(msgTemplate, "<placeholder_value>");
    const std::string tsF = extractFieldName(msgTemplate, "<placeholder_ts>");
    const std::string topic0 = buildTopicName("0");
    const std::string topic1 = buildTopicName("1");

    DaqInstanceInit();
    auto clientFb0 = DaqAddMqttDevice("127.0.0.1", 1883);
    auto jsonFb0 = AddSubFb(topic0);
    auto decoderFb0 = AddDecoderFb(valueF, DDSM::ExtractFromMessage, tsF);

    auto clientFb1 = DaqAddMqttDevice("127.0.0.1", 1884);
    auto jsonFb1 = AddSubFb(topic1);
    auto decoderFb1 = AddDecoderFb(valueF, DDSM::ExtractFromMessage, tsF);

    const auto result0 = processTransfer("127.0.0.1", 1883, topic0, DATA_DOUBLE_INT_0, decoderFb0.getSignals()[0]);
    const auto result1 = processTransfer("127.0.0.1", 1884, topic1, DATA_DOUBLE_INT_1, decoderFb1.getSignals()[0]);

    ASSERT_FALSE(result0.mqttFbProblem);
    ASSERT_FALSE(result0.publishingProblem);
    EXPECT_EQ(DATA_DOUBLE_INT_0.size(), result0.dataReceived.size());
    EXPECT_TRUE(compareData(DATA_DOUBLE_INT_0, result0.dataReceived));
    ASSERT_EQ(decoderFb0.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager()));
    EXPECT_NE(decoderFb0.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);

    ASSERT_FALSE(result1.mqttFbProblem);
    ASSERT_FALSE(result1.publishingProblem);
    EXPECT_EQ(DATA_DOUBLE_INT_1.size(), result1.dataReceived.size());
    EXPECT_TRUE(compareData(DATA_DOUBLE_INT_1, result1.dataReceived));
    ASSERT_EQ(decoderFb1.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager()));
    EXPECT_NE(decoderFb1.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

TEST_F(MqttJsonDecoderFbTest, RemovingNestedFunctionBlock)
{
    StartUp();
    AddSubFb(buildTopicName());
    daq::FunctionBlockPtr jsonDecoderFb;
    {
        auto config = PropertyObject();
        config.addProperty(StringProperty(PROPERTY_NAME_DEC_VALUE_NAME, String("temp")));
        ASSERT_NO_THROW(jsonDecoderFb = subMqttFb.addFunctionBlock(JSON_DECODER_FB_NAME, config));
    }
    ASSERT_EQ(subMqttFb.getFunctionBlocks().getCount(), 1u);

    ASSERT_NO_THROW(subMqttFb.removeFunctionBlock(jsonDecoderFb));
    ASSERT_EQ(subMqttFb.getFunctionBlocks().getCount(), 0u);
    ASSERT_EQ(subMqttFb.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager()));
}

TEST_F(MqttJsonDecoderFbTest, PacketWithTheSameTS)
{
    using namespace std::chrono;
    const std::string warnMsg("Domain signal value for one of the received messages is the same as previous.");
    StartUp();
    const std::string topic = buildTopicName();
    const auto msgTemplate = VALID_JSON_DATA_1;
    const std::string valueF = extractFieldName(msgTemplate, "<placeholder_value>");
    AddSubFb(topic);
    AddDecoderFb(valueF, DDSM::ExternalTimestamp, "");

    auto fb = reinterpret_cast<MqttJsonDecoderFbImpl*>(*decoderObj);
    auto buildMsg = [](int64_t value)
    {
        return replacePlaceholder(VALID_JSON_DATA_1, "<placeholder_value>", value);
    };
    auto getTime = []() { return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count(); };
    auto getComponentStatus = [&]() { return decoderObj.getStatusContainer().getStatus("ComponentStatus"); };
    auto getStatusMsg = [&]() { return decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString(); };

    const auto warning = Enumeration("ComponentStatusType", "Warning", daqInstance.getContext().getTypeManager());
    const auto ok = Enumeration("ComponentStatusType", "Ok", daqInstance.getContext().getTypeManager());

    const auto ts = getTime();

    fb->processMessage(buildMsg(1), ts);

    ASSERT_EQ(getComponentStatus(), ok);

    fb->processMessage(buildMsg(2), ts);
    EXPECT_EQ(getComponentStatus(), warning);
    EXPECT_NE(getStatusMsg().find(warnMsg), std::string::npos);

    fb->processMessage(buildMsg(3), getTime());
    EXPECT_EQ(getComponentStatus(), warning);
    EXPECT_NE(getStatusMsg().find(warnMsg), std::string::npos);

    // reconfiguring should reset warning
    decoderObj.setPropertyValue(PROPERTY_NAME_DEC_UNIT, "ppm");
    EXPECT_EQ(getComponentStatus(), ok);
    EXPECT_EQ(getStatusMsg().find(warnMsg), std::string::npos);

    fb->processMessage(buildMsg(3), getTime());
    EXPECT_EQ(getComponentStatus(), ok);
    EXPECT_EQ(getStatusMsg().find(warnMsg), std::string::npos);

    fb->processMessage(buildMsg(3), getTime());
    EXPECT_EQ(getComponentStatus(), ok);
    EXPECT_EQ(getStatusMsg().find(warnMsg), std::string::npos);
}

TEST_F(MqttJsonDecoderFbTest, NestedValueFieldWithDomain)
{
    auto dataToReceive = transferData(DATA_DOUBLE_INT_0, NESTED_JSON_DATA_0);
    ASSERT_EQ(DATA_DOUBLE_INT_0.size(), dataToReceive.size());
    ASSERT_TRUE(compareData(DATA_DOUBLE_INT_0, dataToReceive));
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

TEST_F(MqttJsonDecoderFbTest, NestedValueMixedDepth)
{
    auto dataToReceive = transferData(DATA_DOUBLE_INT_2, NESTED_JSON_DATA_2);
    ASSERT_EQ(DATA_DOUBLE_INT_2.size(), dataToReceive.size());
    ASSERT_TRUE(compareData(DATA_DOUBLE_INT_2, dataToReceive));
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

TEST_F(MqttJsonDecoderFbTest, DeepNestedValueField)
{
    auto dataToReceive = transferData(DATA_DOUBLE_INT_1, DEEP_NESTED_JSON_DATA);
    ASSERT_EQ(DATA_DOUBLE_INT_1.size(), dataToReceive.size());
    ASSERT_TRUE(compareData(DATA_DOUBLE_INT_1, dataToReceive));
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

TEST_F(MqttJsonDecoderFbTest, NestedValueFieldWithoutDomain)
{
    auto dataToReceive = transferDataWithoutDomain(DATA_DOUBLE_INT_1, NESTED_JSON_DATA_1);
    ASSERT_EQ(DATA_DOUBLE_INT_1.size(), dataToReceive.size());
    ASSERT_TRUE(compareData(DATA_DOUBLE_INT_1, dataToReceive));
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing succeeded"), std::string::npos);
}

TEST_F(MqttJsonDecoderFbTest, EscapedDotInValueFieldName)
{
    // "data.a\.b" addresses the "a.b" field of the "data" object, not the "b" field of the "data.a" object
    const std::string json = R"json({"data": {"a.b": 1.5, "a": {"b": 99.5}}})json";

    auto dataToReceive = transferRawMessage<double>(json, "data.a\\.b", DDSM::None);

    ASSERT_EQ(dataToReceive.size(), 1u);
    EXPECT_DOUBLE_EQ(dataToReceive[0], 1.5);
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
}

TEST_F(MqttJsonDecoderFbTest, EscapedDotInTopLevelFieldName)
{
    const std::string json = R"json({"a.b": 2.5})json";

    auto dataToReceive = transferRawMessage<double>(json, "a\\.b", DDSM::None);

    ASSERT_EQ(dataToReceive.size(), 1u);
    EXPECT_DOUBLE_EQ(dataToReceive[0], 2.5);
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
}

TEST_F(MqttJsonDecoderFbTest, EscapedDotInDomainFieldName)
{
    const std::string json = R"json({"value": 3.5, "info.ts": 1761567115})json";

    auto dataToReceive =
        transferRawMessage<std::pair<double, uint64_t>>(json, "value", DDSM::ExtractFromMessage, "info\\.ts");

    ASSERT_EQ(dataToReceive.size(), 1u);
    EXPECT_DOUBLE_EQ(dataToReceive[0].first, 3.5);
    EXPECT_EQ(dataToReceive[0].second, 1761567115000000ull);
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
}

TEST_F(MqttJsonDecoderFbTest, EscapedBackslashInFieldName)
{
    // The JSON field name is "a\b", the escaped path for it is "a\\b"
    const std::string json = R"json({"a\\b": 4.5})json";

    auto dataToReceive = transferRawMessage<double>(json, "a\\\\b", DDSM::None);

    ASSERT_EQ(dataToReceive.size(), 1u);
    EXPECT_DOUBLE_EQ(dataToReceive[0], 4.5);
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
}

TEST_F(MqttJsonDecoderFbTest, UnescapedDotStaysAPathSeparator)
{
    // Without the escaping "a.b" still means the "b" field of the "a" object
    const std::string json = R"json({"a.b": 5.5})json";

    auto dataToReceive = transferRawMessage<double>(json, "a.b", DDSM::None);

    ASSERT_EQ(dataToReceive.size(), 0u);
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Error", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing failed"),
              std::string::npos);
}

TEST_F(MqttJsonDecoderFbTest, ArrayIndexInValueFieldPath)
{
    const std::string json = R"json({"sensors": [{"temp": 1.5}, {"temp": 2.5}, {"temp": 3.5}]})json";

    auto dataToReceive = transferRawMessage<double>(json, "sensors[1].temp", DDSM::None);

    ASSERT_EQ(dataToReceive.size(), 1u);
    EXPECT_DOUBLE_EQ(dataToReceive[0], 2.5);
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
}

TEST_F(MqttJsonDecoderFbTest, ArrayIndexAtTheEndOfThePath)
{
    const std::string json = R"json({"data": {"values": [1.5, 2.5, 3.5]}})json";

    auto dataToReceive = transferRawMessage<double>(json, "data.values[2]", DDSM::None);

    ASSERT_EQ(dataToReceive.size(), 1u);
    EXPECT_DOUBLE_EQ(dataToReceive[0], 3.5);
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
}

TEST_F(MqttJsonDecoderFbTest, ChainedArrayIndexes)
{
    const std::string json = R"json({"matrix": [[1.5, 2.5], [3.5, 4.5]]})json";

    auto dataToReceive = transferRawMessage<double>(json, "matrix[1][0]", DDSM::None);

    ASSERT_EQ(dataToReceive.size(), 1u);
    EXPECT_DOUBLE_EQ(dataToReceive[0], 3.5);
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
}

TEST_F(MqttJsonDecoderFbTest, ArrayIndexSelectsAnArrayOfSamples)
{
    // An indexed element may be an array itself, and then it produces several samples
    const std::string json = R"json({"matrix": [[1.5, 2.5], [3.5, 4.5]]})json";

    auto dataToReceive = transferRawMessage<std::vector<double>>(json, "matrix[0]", DDSM::None);

    ASSERT_EQ(dataToReceive.size(), 1u);
    EXPECT_TRUE(equal(dataToReceive[0], std::vector<double>{1.5, 2.5}));
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
}

TEST_F(MqttJsonDecoderFbTest, ArrayIndexInDomainFieldPath)
{
    const std::string json = R"json({"value": 3.5, "info": {"ts": [1761567115, 1761567116]}})json";

    auto dataToReceive =
        transferRawMessage<std::pair<double, uint64_t>>(json, "value", DDSM::ExtractFromMessage, "info.ts[1]");

    ASSERT_EQ(dataToReceive.size(), 1u);
    EXPECT_DOUBLE_EQ(dataToReceive[0].first, 3.5);
    EXPECT_EQ(dataToReceive[0].second, 1761567116000000ull);
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
}

TEST_F(MqttJsonDecoderFbTest, ArrayIndexOutOfRange)
{
    const std::string json = R"json({"values": [1.5, 2.5]})json";

    auto dataToReceive = transferRawMessage<double>(json, "values[2]", DDSM::None);

    ASSERT_EQ(dataToReceive.size(), 0u);
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Error", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing failed"),
              std::string::npos);
}

TEST_F(MqttJsonDecoderFbTest, ArrayIndexOnNonArrayField)
{
    const std::string json = R"json({"value": 1.5})json";

    auto dataToReceive = transferRawMessage<double>(json, "value[0]", DDSM::None);

    ASSERT_EQ(dataToReceive.size(), 0u);
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Error", decoderObj.getContext().getTypeManager()));
}

TEST_F(MqttJsonDecoderFbTest, EscapedBracketInFieldName)
{
    // The field is named "a[0]", so the bracket has to be escaped to keep it a part of the name
    const std::string json = R"json({"a[0]": 6.5, "a": [7.5]})json";

    auto dataToReceive = transferRawMessage<double>(json, "a\\[0]", DDSM::None);

    ASSERT_EQ(dataToReceive.size(), 1u);
    EXPECT_DOUBLE_EQ(dataToReceive[0], 6.5);
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
}

TEST_F(MqttJsonDecoderFbTest, BracketsWhichAreNotAnIndexStayInTheFieldName)
{
    // "[x]" is not a valid index, so the whole segment is a field name and needs no escaping
    const std::string json = R"json({"a[x]": 8.5})json";

    auto dataToReceive = transferRawMessage<double>(json, "a[x]", DDSM::None);

    ASSERT_EQ(dataToReceive.size(), 1u);
    EXPECT_DOUBLE_EQ(dataToReceive[0], 8.5);
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Ok", decoderObj.getContext().getTypeManager()));
}

TEST_F(MqttJsonDecoderFbTest, NestedMissingField)
{
    const auto topic = buildTopicName();
    CreateDecoderFB(topic, "data.nonexistent", DDSM::None, "");

    auto signal = getSignals()[0];
    auto reader = daq::PacketReader(signal);

    auto msgs = replacePlaceholders(DATA_DOUBLE_INT_0, DEEP_NESTED_JSON_DATA);
    for (const auto& str : msgs)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        onSignalsMessage({topic, std::vector<uint8_t>(str.begin(), str.end()), 1, 0});
    }

    auto dataToReceive = read<double>(reader, signal, 1000);
    ASSERT_EQ(0u, dataToReceive.size());
    ASSERT_EQ(decoderObj.getStatusContainer().getStatus("ComponentStatus"),
              Enumeration("ComponentStatusType", "Error", decoderObj.getContext().getTypeManager()));
    EXPECT_NE(decoderObj.getStatusContainer().getStatusMessage("ComponentStatus").toStdString().find("Parsing failed"), std::string::npos);
}