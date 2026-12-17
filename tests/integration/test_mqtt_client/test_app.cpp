#ifdef DAQMODULES_MQTT_SDK_3_40
// An installed openDAQ 3.40 has no headers of the library init functions
#include <opendaq/module_manager_factory.h>
#else
#include <opendaq/module_manager_init.h>
#include <opendaq/opendaq_init.h>
#endif
#include <coreobjects/util.h>
#include <testutils/testutils.h>
#include <testutils/daq_memcheck_listener.h>

int main(int argc, char** args)
{
    daq::daqInitializeCoreObjectsTesting();
#ifdef DAQMODULES_MQTT_SDK_3_40
    daq::ModuleManager("[[none]]");
#else
    daqInitModuleManagerLibrary();
    daqInitOpenDaqLibrary();
#endif

    testing::InitGoogleTest(&argc, args);

    testing::TestEventListeners& listeners = testing::UnitTest::GetInstance()->listeners();
    listeners.Append(new DaqMemCheckListener());

    auto res = RUN_ALL_TESTS();

    return res;
}
