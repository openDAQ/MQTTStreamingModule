#include <coreobjects/exceptions.h>
#include <mqtt_streaming_module/module_dll.h>
#ifndef DAQMODULES_MQTT_SDK_3_40
#include <opendaq/authentication_method_factory.h>
#include <opendaq/security_exceptions.h>
#endif
#include <opendaq/config_provider_factory.h>
#include <opendaq/device_info_factory.h>
#include <opendaq/instance_factory.h>
#include <testutils/testutils.h>
#include <chrono>

using namespace daq;

// File-private helpers in a namespace unique to the file - a unity build merges the test sources into one translation unit
namespace mqtt_client_authentication_test
{

// The broker started by `tests/broker/start_test_broker.{sh,ps1}`:
// - anonymous clients allowed; a client sending a user name must match the password file
constexpr const char* AnonymousAllowedConnectionString = "daq.mqtt://127.0.0.1:1883";
// - anonymous clients rejected; the password file only
constexpr const char* AnonymousProhibitedConnectionString = "daq.mqtt://127.0.0.1:1884";
// - the single user of the password file
constexpr const char* UserName = "daq_test_user";
constexpr const char* Password = "daq_test_password";

constexpr const char* DeviceTypeId = "OpenDAQMQTTDevice";

// An instance with no modules but the MQTT module - no module folder is scanned, nor devices on add
InstancePtr createInstance()
{
    auto instance = InstanceBuilder()
                        .addConfigProvider(CmdLineArgsConfigProvider(List<IString>("-CModuleManager_ScanOnAdd=false")))
                        .setModulePath("[[none]]")
                        .build();

    ModulePtr module;
    createModule(&module, instance.getContext());
    instance.getModuleManager().addModule(module);
    return instance;
}

// Creates the add-device config the credentials are supplied with:
// `useLegacyConfig == true` - the legacy default add-device config, via the "Username"/"Password" of its device type config,
// `useLegacyConfig == false` - an IAddDeviceConfig, via the supplied credential of its authentication config; needs openDAQ 3.50
PropertyObjectPtr createAddDeviceConfig(const InstancePtr& instance,
                                        [[maybe_unused]] const std::string& connectionString,
                                        [[maybe_unused]] bool useLegacyConfig)
{
#ifndef DAQMODULES_MQTT_SDK_3_40
    if (!useLegacyConfig)
        return instance.createAddDeviceConfig(DeviceInfo(connectionString)).asPtr<IPropertyObject>();
#endif
    // The legacy config mode exercises the still-functional but deprecated legacy add-device config API
#if defined(__GNUC__)
    #pragma GCC diagnostic push
    #pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
#ifdef _MSC_VER
    #pragma warning(push)
    #pragma warning(disable : 4996)
#endif
    return instance.createDefaultAddDeviceConfig();
#ifdef _MSC_VER
    #pragma warning(pop)
#endif
#if defined(__GNUC__)
    #pragma GCC diagnostic pop
#endif
}

void setCredentials(const PropertyObjectPtr& config, const std::string& userName, const std::string& password, bool useLegacyConfig)
{
    if (useLegacyConfig)
    {
        const PropertyObjectPtr deviceTypeConfig = config.getPropertyValue(std::string("Device.") + DeviceTypeId);
        deviceTypeConfig.setPropertyValue("Username", userName);
        deviceTypeConfig.setPropertyValue("Password", password);
        return;
    }

#ifndef DAQMODULES_MQTT_SDK_3_40
    const auto authConfig = config.asPtr<IAddDeviceConfig>().getAuthenticationConfig();
    authConfig.setAuthenticationMethod(StandardUserNamePasswordId);
    authConfig.setSuppliedCredential(Dict<IString, IString>({{"UserName", userName}, {"Password", password}}));
#endif
}

std::string configModeName(const testing::TestParamInfo<bool>& info)
{
    return info.param ? "LegacyConfig" : "AddDeviceConfig";
}

}  // namespace mqtt_client_authentication_test

using namespace mqtt_client_authentication_test;

class MqttClientAuthenticationTest : public testing::Test
{
protected:
    void SetUp() override
    {
        instance = createInstance();
    }

    PropertyObjectPtr createConfig(const std::string& connectionString, bool useLegacyConfig)
    {
        return createAddDeviceConfig(instance, connectionString, useLegacyConfig);
    }

    PropertyObjectPtr createConfig(const std::string& connectionString,
                                   const std::string& userName,
                                   const std::string& password,
                                   bool useLegacyConfig)
    {
        auto config = createAddDeviceConfig(instance, connectionString, useLegacyConfig);
        setCredentials(config, userName, password, useLegacyConfig);
        return config;
    }

    PropertyObjectPtr createTypeConfig(const std::string& userName, const std::string& password)
    {
        auto config = instance.getAvailableDeviceTypes().get(DeviceTypeId).createDefaultConfig();
        config.setPropertyValue("Username", userName);
        config.setPropertyValue("Password", password);
        return config;
    }

    InstancePtr instance;
};

class MqttClientAuthenticationConfigTest : public MqttClientAuthenticationTest, public testing::WithParamInterface<bool>
{
};

#ifndef DAQMODULES_MQTT_SDK_3_40

TEST_F(MqttClientAuthenticationTest, DeviceTypeAuthenticationMethods)
{
    const auto deviceType = instance.getAvailableDeviceTypes().get(DeviceTypeId);

    const auto authConfig = deviceType.createAuthenticationConfig();
    ASSERT_EQ(authConfig.getAvailableAuthenticationMethods().getKeyList(), List<IString>(StandardAnonymousId, StandardUserNamePasswordId));

    // "Anonymous" is added first, so it is the default selection
    ASSERT_EQ(authConfig.getAuthenticationMethod().getId(), StandardAnonymousId);
}

#endif

TEST_P(MqttClientAuthenticationConfigTest, AnonymousProhibited)
{
    const bool useLegacyConfig = GetParam();
    const std::string connectionString = AnonymousProhibitedConnectionString;

    // "Anonymous" is the default authentication method
    ASSERT_THROW(instance.addDevice(connectionString), AuthenticationFailedException);
    ASSERT_THROW(instance.addDevice(connectionString, createConfig(connectionString, useLegacyConfig)), AuthenticationFailedException);

    ASSERT_THROW(instance.addDevice(connectionString, createConfig(connectionString, UserName, "wrongPass", useLegacyConfig)),
                 AuthenticationFailedException);
    ASSERT_THROW(instance.addDevice(connectionString, createConfig(connectionString, "unknownUser", "unknownPass", useLegacyConfig)),
                 AuthenticationFailedException);

    DevicePtr device;
    ASSERT_NO_THROW(device = instance.addDevice(connectionString, createConfig(connectionString, UserName, Password, useLegacyConfig)));
    ASSERT_TRUE(device.assigned());
    ASSERT_EQ(device.getPropertyValue("Username"), UserName);
}

TEST_P(MqttClientAuthenticationConfigTest, AnonymousAllowed)
{
    const bool useLegacyConfig = GetParam();
    const std::string connectionString = AnonymousAllowedConnectionString;

    DevicePtr anonymousDevice;
    ASSERT_NO_THROW(anonymousDevice = instance.addDevice(connectionString, createConfig(connectionString, useLegacyConfig)));
    ASSERT_TRUE(anonymousDevice.assigned());
    ASSERT_EQ(anonymousDevice.getPropertyValue("Username"), "");
    instance.removeDevice(anonymousDevice);

    // a user name is checked against the password file even where anonymous clients are allowed
    ASSERT_THROW(instance.addDevice(connectionString, createConfig(connectionString, UserName, "wrongPass", useLegacyConfig)),
                 AuthenticationFailedException);

    DevicePtr device;
    ASSERT_NO_THROW(device = instance.addDevice(connectionString, createConfig(connectionString, UserName, Password, useLegacyConfig)));
    ASSERT_TRUE(device.assigned());
    ASSERT_EQ(device.getPropertyValue("Username"), UserName);
}

#ifdef DAQMODULES_MQTT_SDK_3_40

INSTANTIATE_TEST_SUITE_P(ConfigMode, MqttClientAuthenticationConfigTest, testing::Values(true), configModeName);

#else

INSTANTIATE_TEST_SUITE_P(ConfigMode, MqttClientAuthenticationConfigTest, testing::Bool(), configModeName);

TEST_F(MqttClientAuthenticationTest, UserNamePasswordWithoutCredentials)
{
    // no supplied credential and no credential provider registered
    const auto config = instance.createAddDeviceConfig(DeviceInfo(AnonymousProhibitedConnectionString));
    config.getAuthenticationConfig().setAuthenticationMethod(StandardUserNamePasswordId);
    ASSERT_THROW(instance.addDevice(AnonymousProhibitedConnectionString, config.asPtr<IPropertyObject>()), CredentialsRequiredException);
}

#endif

// The device type config with the "Username"/"Password" properties, passed to `addDevice` as is - the module manager of
// openDAQ 3.50 converts them into the authentication config, on 3.40 the module reads them itself
TEST_F(MqttClientAuthenticationTest, LegacyTypeConfigCredentials)
{
    const std::string connectionString = AnonymousProhibitedConnectionString;

    ASSERT_THROW(instance.addDevice(connectionString, createTypeConfig("", "")), AuthenticationFailedException);
    // a password without a user name is ignored - still anonymous
    ASSERT_THROW(instance.addDevice(connectionString, createTypeConfig("", Password)), AuthenticationFailedException);
    ASSERT_THROW(instance.addDevice(connectionString, createTypeConfig(UserName, "wrongPass")), AuthenticationFailedException);

    DevicePtr device;
    ASSERT_NO_THROW(device = instance.addDevice(connectionString, createTypeConfig(UserName, Password)));
    ASSERT_TRUE(device.assigned());
    ASSERT_EQ(device.getPropertyValue("Username"), UserName);
}

// The password is ignored, so the connection is anonymous
TEST_F(MqttClientAuthenticationTest, PasswordWithoutUserName)
{
    DevicePtr device;
    ASSERT_NO_THROW(device = instance.addDevice(AnonymousAllowedConnectionString, createTypeConfig("", Password)));
    ASSERT_TRUE(device.assigned());
    ASSERT_EQ(device.getPropertyValue("Username"), "");
}

// A rejection by the broker fails the device creation at once, not after the connection timeout
TEST_F(MqttClientAuthenticationTest, RejectionDoesNotWaitForConnectionTimeout)
{
    using namespace std::chrono_literals;

    auto config = createTypeConfig(UserName, "wrongPass");
    config.setPropertyValue("ConnectionTimeout", 10000);

    const auto start = std::chrono::steady_clock::now();
    ASSERT_THROW(instance.addDevice(AnonymousProhibitedConnectionString, config), AuthenticationFailedException);
    ASSERT_LT(std::chrono::steady_clock::now() - start, 5s);
}

#ifndef DAQMODULES_MQTT_SDK_3_40

// Devices are created with login parameters only - the module manager always passes them to `createDevice2`
TEST_F(MqttClientAuthenticationTest, CreateDeviceNotImplemented)
{
    ModulePtr module;
    createModule(&module, instance.getContext());
    ASSERT_THROW(module.createDevice(AnonymousAllowedConnectionString, nullptr, createTypeConfig(UserName, Password)),
                 NotImplementedException);
}

#endif
