#include <coreobjects/property_factory.h>
#include <coreobjects/property_object_factory.h>
#include <coretypes/version_info_factory.h>
#include <mqtt_streaming_module/constants.h>
#include <mqtt_streaming_module/mqtt_streaming_module_impl.h>
#include <mqtt_streaming_module/helper.h>
#include <mqtt_streaming_module/mqtt_client_device_impl.h>
#include <mqtt_streaming_module/version.h>
#include <opendaq/address_info_factory.h>
#ifndef DAQMODULES_MQTT_SDK_3_40
#include <opendaq/authentication_method_factory.h>
#include <opendaq/security_exceptions.h>
#include <opendaq/transport_option_factory.h>
#endif
#include <opendaq/custom_log.h>
#include <opendaq/device_info_factory.h>
#include <opendaq/device_type_factory.h>
#include <opendaq/mirrored_signal_config_ptr.h>
#include <opendaq/search_filter_factory.h>

#include <regex>

BEGIN_NAMESPACE_OPENDAQ_MQTT_STREAMING_MODULE

static const std::regex RegexIpv6Hostname(R"(^(.+://)?(\[[a-fA-F0-9:]+(?:\%[a-zA-Z0-9_\.-~]+)?\])(?::(\d+))?(/.*)?$)");
static const std::regex RegexIpv4Hostname(R"(^(.+://)?([^:/\s]+)(?::(\d+))?(/.*)?$)");

#ifndef DAQMODULES_MQTT_SDK_3_40

namespace
{

// The module manager always passes the transport option it resolved
TransportOptionPtr RequiredTransportOption(const ConnectionParamsPtr& params)
{
    const TransportOptionPtr option = params.getTransportOption();
    if (!option.assigned())
    {
        DAQ_THROW_EXCEPTION(InvalidParameterException,
                            R"(Connection parameters of "{}" have no transport option, set one with IConnectionParamsBuilder)",
                            params.getConnectionString());
    }

    return option;
}

// A Port changed in the config comes first, and must not differ from a port set in the transport config.
Int ConnectionPort(const ConnectionParamsPtr& params,
                   const PropertyObjectPtr& config,
                   const TransportOptionPtr& option,
                   [[maybe_unused]] const LoggerComponentPtr& loggerComponent)
{
    const Int configPort = config.getPropertyValue(PROPERTY_NAME_CLIENT_BROKER_PORT);
    if (configPort != DEFAULT_PORT)
    {
        const StringPtr connectionString = params.getConnectionString();
        if (params.getPortExplicit() && configPort != option.getPort())
        {
            DAQ_THROW_EXCEPTION(InvalidParameterException,
                                R"(Config property "Port" of "{}" is {}, but the transport config sets port {}, set only the latter)",
                                connectionString,
                                configPort,
                                option.getPort());
        }

        LOG_D(R"(Connecting to "{}" at port {} set by the deprecated "Port" config property (port of the transport option: {}))",
              connectionString,
              configPort,
              option.getPort());
        return configPort;
    }
    return option.getPort();
}

}

#endif

MqttStreamingModule::MqttStreamingModule(ContextPtr context)
    : Module(MODULE_NAME,
             daq::VersionInfo(MQTT_STREAM_MODULE_MAJOR_VERSION,
                              MQTT_STREAM_MODULE_MINOR_VERSION,
                              MQTT_STREAM_MODULE_PATCH_VERSION),
             std::move(context),
             MODULE_ID)
{
    loggerComponent = this->context.getLogger().getOrAddComponent(SHORT_MODULE_NAME);
}

DictPtr<IString, IDeviceType> MqttStreamingModule::onGetAvailableDeviceTypes()
{
    auto result = Dict<IString, IDeviceType>();

    auto deviceType = createDeviceType();
    result.set(deviceType.getId(), deviceType);
    return result;
}

#ifdef DAQMODULES_MQTT_SDK_3_40

DevicePtr MqttStreamingModule::onCreateDevice(const StringPtr& connectionString,
                                              const ComponentPtr& parent,
                                              const PropertyObjectPtr& config)
{

#else

DevicePtr MqttStreamingModule::onCreateDevice(const StringPtr& /*connectionString*/,
                                              const ComponentPtr& /*parent*/,
                                              const PropertyObjectPtr& /*config*/)
{
    // The device type supports authentication methods, so the module manager always passes login parameters to
    // `createDevice2`; the credentials come from them only.
    DAQ_THROW_EXCEPTION(NotImplementedException,
                        "The MQTT client device cannot be created without login parameters; "
                        "for an anonymous connection, pass them with the \"Anonymous\" authentication method");
}

DevicePtr MqttStreamingModule::onCreateDevice2(const ComponentPtr& parent, const ConnectionParamsPtr& params)
{
    const LoginParametersPtr loginParameters = params.getLoginParameters();
    if (!loginParameters.assigned())
        return Module::onCreateDevice2(parent, params);

    const StringPtr connectionString = params.getConnectionString();
    const PropertyObjectPtr config = params.getConfig();

#endif

    if (!context.assigned())
        DAQ_THROW_EXCEPTION(InvalidParameterException, "Context is not available.");
    if (!connectionString.assigned())
        DAQ_THROW_EXCEPTION(ArgumentNullException, "Connection string is not assigned.");

    PropertyObjectPtr deviceConfig = populateDefaultConfig(config);

#ifdef DAQMODULES_MQTT_SDK_3_40
    // MQTT 3.1.1 forbids a password without a user name, a broker closes such a connection without a reason.
    const StringPtr username = deviceConfig.getPropertyValue(PROPERTY_NAME_CLIENT_USERNAME);
    const StringPtr password = deviceConfig.getPropertyValue(PROPERTY_NAME_CLIENT_PASSWORD);
    if (username.getLength() == 0 && password.getLength() != 0)
    {
        LOG_W("MQTT: the password is ignored because the user name is empty, connecting anonymously");
        deviceConfig.setPropertyValue(PROPERTY_NAME_CLIENT_PASSWORD, "");
    }
#else
    // The login credentials replace any "Username"/"Password" of the device config - no credentials, anonymous connection
    const auto credentials = GetLoginCredentials(loginParameters);
    deviceConfig.setPropertyValue(PROPERTY_NAME_CLIENT_USERNAME, credentials.hasKey("UserName") ? credentials.get("UserName") : String(""));
    deviceConfig.setPropertyValue(PROPERTY_NAME_CLIENT_PASSWORD, credentials.hasKey("Password") ? credentials.get("Password") : String(""));
#endif

    auto conParam = parseConnectionString(connectionString);

#ifdef DAQMODULES_MQTT_SDK_3_40
    // A port in the connection string wins over the Port property; the property is the fallback.
    if (conParam.port == 0)
        conParam.port = static_cast<uint16_t>(deviceConfig.getPropertyValue(PROPERTY_NAME_CLIENT_BROKER_PORT).asPtr<IInteger>());
#else
    const TransportOptionPtr transportOption = RequiredTransportOption(params);
    conParam.port = static_cast<uint16_t>(ConnectionPort(params, deviceConfig, transportOption, loggerComponent));
#endif
    // The device shows the port it is connected at
    deviceConfig.setPropertyValue(PROPERTY_NAME_CLIENT_BROKER_PORT, conParam.port);

    const auto formedConnectionString = formatConnectionString(conParam);

    StringPtr localId;
    {
        std::scoped_lock lock(sync);
        localId = String(fmt::format("{}{}", MQTT_LOCAL_CLIENT_DEVICE_ID_PREFIX, deviceIndex++));
    }

    DevicePtr device = createWithImplementation<IDevice, MqttClientDeviceImpl>(
        context, parent, localId, formedConnectionString, conParam.host, deviceConfig);

    const auto deviceType = createDeviceType();
    ServerCapabilityConfigPtr connectionInfo = device.getInfo().getConfigurationConnectionInfo();
    connectionInfo.setProtocolId(deviceType.getId());
    connectionInfo.setProtocolName(deviceType.getId());
    connectionInfo.setProtocolType(ProtocolType::Unknown);
    connectionInfo.setConnectionType("TCP/IP");
    connectionInfo.addAddress(conParam.host);
    connectionInfo.setPrefix(CLIENT_DEVICE_CONN_PREFIX);
    connectionInfo.setConnectionString(formedConnectionString);
#ifdef DAQMODULES_MQTT_SDK_3_40
    connectionInfo.setPort(conParam.port);
#else
    // The connection info lists only the option the connection uses, at the port it is connected to
    auto connectedOptions = Dict<IString, ITransportOption>();
    connectedOptions.set(transportOption.getId(), TransportOptionBuilderCopy(transportOption).setPort(conParam.port).build());
    connectionInfo.setAvailableTransportOptions(connectedOptions);
#endif

    LOG_I("MQTT device (GlobalId: {}) created", device.getGlobalId());

    return device;
}

MqttStreamingModule::BrokerAddress MqttStreamingModule::parseConnectionString(const StringPtr& connectionString)
{
    const std::string url = connectionString.toStdString();
    MqttStreamingModule::BrokerAddress conParam;
    std::smatch match;
    bool parsed = std::regex_search(url, match, RegexIpv6Hostname);
    if (!parsed)
        parsed = std::regex_search(url, match, RegexIpv4Hostname);

    if (!parsed)
        DAQ_THROW_EXCEPTION(InvalidParameterException, "Could not parse connection string: {}", connectionString);

    const std::string prefix = match[1].matched ? match[1].str() : "";
    const auto expectedPrefix = std::string(CLIENT_DEVICE_CONN_PREFIX) + "://";
    if (prefix != expectedPrefix)
        DAQ_THROW_EXCEPTION(InvalidParameterException,
                            "Connection string \"{}\" does not start with \"{}\"",
                            connectionString,
                            expectedPrefix);


    conParam.host = match[2].str();
    if (conParam.host.empty())
        DAQ_THROW_EXCEPTION(InvalidParameterException, "Connection string \"{}\" carries no broker host", connectionString);

    if (match[3].matched)
    {
        const auto portValue = std::stoi(match[3].str());
        if (portValue < 1 || portValue > 65535)
            DAQ_THROW_EXCEPTION(InvalidParameterException, "Port {} in connection string is out of range", portValue);
        conParam.port = static_cast<uint16_t>(portValue);
    }

    return conParam;
}

StringPtr MqttStreamingModule::formatConnectionString(const MqttStreamingModule::BrokerAddress& conParam)
{
    return String(fmt::format("{}://{}:{}", CLIENT_DEVICE_CONN_PREFIX, conParam.host, conParam.port));
}

#ifndef DAQMODULES_MQTT_SDK_3_40

DictPtr<IString, IString> MqttStreamingModule::GetLoginCredentials(const LoginParametersPtr& loginParameters)
{
    const StringPtr methodId = loginParameters.getAuthenticationMethod().getId();
    // "Anonymous" method - no credentials, connect anonymously
    if (methodId == StandardAnonymousId)
        return Dict<IString, IString>();

    if (methodId == StandardUserNamePasswordId)
    {
        const DictPtr<IString, IString> credentials = loginParameters.getCredentials();
        if (!credentials.assigned() || !credentials.hasKey("UserName") || !credentials.hasKey("Password"))
            DAQ_THROW_EXCEPTION(CredentialsRequiredException,
                                "Authentication method \"{}\" requires the \"UserName\" and \"Password\" credentials",
                                methodId);
        return credentials;
    }

    DAQ_THROW_EXCEPTION(NotSupportedException, "Authentication method \"{}\" is not supported by the MQTT client", methodId);
}

#endif

DeviceTypePtr MqttStreamingModule::createDeviceType()
{
    return MqttClientDeviceImpl::CreateType();
}

PropertyObjectPtr MqttStreamingModule::populateDefaultConfig(const PropertyObjectPtr& config)
{
    const auto defConfig = MqttClientDeviceImpl::CreateDefaultConfig();
    if (!config.assigned())
        return defConfig;
    for (const auto& prop : defConfig.getAllProperties())
    {
        const auto name = prop.getName();
        if (config.hasProperty(name))
            defConfig.setPropertyValue(name, config.getPropertyValue(name));
    }

    return defConfig;
}

END_NAMESPACE_OPENDAQ_MQTT_STREAMING_MODULE
