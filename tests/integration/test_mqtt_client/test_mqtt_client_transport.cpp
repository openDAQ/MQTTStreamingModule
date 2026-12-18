#include <coreobjects/exceptions.h>
#include <mqtt_streaming_module/module_dll.h>
#include <opendaq/authentication_method_factory.h>
#include <opendaq/config_provider_factory.h>
#include <opendaq/connection_params_factory.h>
#include <opendaq/device_info_factory.h>
#include <opendaq/instance_factory.h>
#include <opendaq/login_parameters_factory.h>
#include <opendaq/security_exceptions.h>
#include <testutils/testutils.h>

using namespace daq;

class MqttClientTransportTest : public testing::Test
{
protected:
    // The default port of the test broker (`tests/broker/start_test_broker.{sh,ps1}`), anonymous clients allowed
    static constexpr Int DefaultPort = 1883;
    // The other port of the test broker rejects anonymous clients, so an anonymous add tells the two ports apart
    static constexpr Int AuthenticatedPort = 1884;
    static constexpr const char* UserName = "daq_test_user";
    static constexpr const char* Password = "daq_test_password";

    static constexpr const char* Host = "daq.mqtt://127.0.0.1";
    static constexpr const char* DeviceTypeId = "OpenDAQMQTTDevice";
    static constexpr const char* TcpTransport = "tcp";

    static std::string connectionStringAt(Int port)
    {
        return fmt::format("{}:{}", Host, port);
    }

    // An instance with no modules but the MQTT module - no module folder is scanned, nor devices on add
    void SetUp() override
    {
        instance = InstanceBuilder()
                       .addConfigProvider(CmdLineArgsConfigProvider(List<IString>("-CModuleManager_ScanOnAdd=false")))
                       .setModulePath("[[none]]")
                       .build();

        createModule(&module, instance.getContext());
        instance.getModuleManager().addModule(module);
    }

    // The add config of a broker address, with the credentials the authenticated port needs
    AddDeviceConfigPtr createConfig(const std::string& connectionString)
    {
        const auto config = instance.createAddDeviceConfig(DeviceInfo(connectionString));
        const auto authConfig = config.getAuthenticationConfig();
        authConfig.setAuthenticationMethod(StandardUserNamePasswordId);
        authConfig.setSuppliedCredential(Dict<IString, IString>({{"UserName", UserName}, {"Password", Password}}));
        return config;
    }

    DevicePtr addDevice(const AddDeviceConfigPtr& config)
    {
        return instance.addDevice("", config.asPtr<IPropertyObject>());
    }

    // Checks the port the device is connected at, and removes the device
    void expectConnectedAt(const DevicePtr& device, Int port)
    {
        ASSERT_TRUE(device.assigned());
        ASSERT_EQ(device.getPropertyValue("Port"), port);
        ASSERT_EQ(device.getInfo().getConnectionString(), connectionStringAt(port));

        const auto connectionInfo = device.getInfo().getConfigurationConnectionInfo();
        ASSERT_EQ(connectionInfo.getPort(), port);
        ASSERT_EQ(connectionInfo.getConnectionString(), connectionStringAt(port));
        const auto connectedOptions = connectionInfo.getAvailableTransportOptions();
        ASSERT_EQ(connectedOptions.getKeyList(), List<IString>(TcpTransport));
        ASSERT_EQ(connectedOptions.get(TcpTransport).getPort(), port);

        instance.removeDevice(device);
    }

    InstancePtr instance;
    ModulePtr module;
};

TEST_F(MqttClientTransportTest, ConnectionStringPort)
{
    expectConnectedAt(instance.addDevice(Host), DefaultPort);
    expectConnectedAt(instance.addDevice(connectionStringAt(DefaultPort)), DefaultPort);

    // an anonymous client is rejected at the authenticated port only
    ASSERT_THROW(instance.addDevice(connectionStringAt(AuthenticatedPort)), AuthenticationFailedException);
    expectConnectedAt(addDevice(createConfig(connectionStringAt(AuthenticatedPort))), AuthenticatedPort);
}

TEST_F(MqttClientTransportTest, TransportConfigPort)
{
    const auto config = createConfig(Host);
    ASSERT_EQ(config.getTransportConfig().getTransportOption().getId(), TcpTransport);
    config.getTransportConfig().setPort(AuthenticatedPort);
    expectConnectedAt(addDevice(config), AuthenticatedPort);
}

// A changed "Port" of the type config is the port to connect at, whatever port the connection string names
TEST_F(MqttClientTransportTest, ChangedPortProperty)
{
    const auto config = createConfig(connectionStringAt(DefaultPort));
    config.getTypeConfig().setPropertyValue("Port", AuthenticatedPort);
    expectConnectedAt(addDevice(config), AuthenticatedPort);

    // the type config alone, as a legacy application passes it
    auto typeConfig = instance.getAvailableDeviceTypes().get(DeviceTypeId).createDefaultConfig();
    typeConfig.setPropertyValue("Port", AuthenticatedPort);
    typeConfig.setPropertyValue("Username", UserName);
    typeConfig.setPropertyValue("Password", Password);
    expectConnectedAt(instance.addDevice(Host, typeConfig), AuthenticatedPort);
}

TEST_F(MqttClientTransportTest, ChangedPortPropertyAndTransportConfigPort)
{
    const auto conflicting = createConfig(Host);
    conflicting.getTypeConfig().setPropertyValue("Port", AuthenticatedPort);
    conflicting.getTransportConfig().setPort(DefaultPort);
    ASSERT_THROW(addDevice(conflicting), InvalidParameterException);

    const auto equal = createConfig(Host);
    equal.getTypeConfig().setPropertyValue("Port", AuthenticatedPort);
    equal.getTransportConfig().setPort(AuthenticatedPort);
    expectConnectedAt(addDevice(equal), AuthenticatedPort);
}

// The module manager always passes the transport option it resolved
TEST_F(MqttClientTransportTest, CreateDeviceWithoutTransportOption)
{
    const auto deviceType = module.getAvailableDeviceTypes().get(DeviceTypeId);
    const auto params = ConnectionParamsBuilder()
                            .setComponentType(deviceType)
                            .setConnectionString(Host)
                            .setConfig(deviceType.createDefaultConfig())
                            .setLoginParameters(
                                LoginParametersBuilder().setAuthenticationMethod(StandardAnonymousAuthenticationMethod()).build())
                            .build();
    ASSERT_THROW(module.createDevice2(nullptr, params), InvalidParameterException);
}
