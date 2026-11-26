// Coverage tests that drive the private handlers of Watchdog and force
// the D-Bus error paths by using a mocked sd_bus.
#include <systemd/sd-bus.h>

#include <sdbusplus/bus.hpp>
#include <sdbusplus/test/sdbus_mock.hpp>
#include <sdeventplus/event.hpp>

#include <cerrno>
#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

// Test-only access to the private handlers; production code is untouched.
#define private public
#include "watchdog.hpp"
#undef private

namespace phosphor
{
namespace watchdog
{

using namespace std::chrono_literals;
using ::testing::_;
using ::testing::DoAll;
using ::testing::NiceMock;
using ::testing::Return;
using ::testing::SetArgPointee;

class WdogMockTest : public ::testing::Test
{
  public:
    WdogMockTest() :
        event(sdeventplus::Event::get_default()),
        bus(sdbusplus::get_mocked_new(&mock))
    {
        // An open connection is needed to be able to create real messages
        sd_bus_default(&realBus);
    }

    ~WdogMockTest() override
    {
        wdog.reset();
        sd_bus_unref(realBus);
    }

    void make(Watchdog::ActionTargetMap targets = {},
              std::optional<Watchdog::Fallback> fallback = std::nullopt,
              uint64_t defaultInterval = 0)
    {
        wdog = std::make_unique<Watchdog>(bus, path, event, std::move(targets),
                                          std::move(fallback), 0,
                                          defaultInterval, false);
    }

    // Every method call message is created, but appending to it throws.
    // sdbusplus ignores the return codes of the append calls, so the mock
    // has to throw to unwind through the argument temporaries.
    void failMethodAppend()
    {
        // The message deleter calls the real sd_bus_message_unref(), so the
        // message has to be a real one
        ON_CALL(mock, sd_bus_message_new_method_call(_, _, _, _, _, _))
            .WillByDefault([this](sd_bus*, sd_bus_message** m, const char* dest,
                                  const char* objPath, const char* intf,
                                  const char* member) {
                return sd_bus_message_new_method_call(realBus, m, dest, objPath,
                                                      intf, member);
            });
        ON_CALL(mock, sd_bus_message_open_container(_, _, _))
            .WillByDefault([](sd_bus_message*, char, const char*) -> int {
                throw sdbusplus::exception::SdBusError(EINVAL,
                                                       "open_container");
            });
    }

    void failSignal()
    {
        ON_CALL(mock, sd_bus_message_new_signal(_, _, _, _, _))
            .WillByDefault(Return(-EINVAL));
    }

    NiceMock<sdbusplus::SdBusMock> mock;
    sdeventplus::Event event;
    sdbusplus::bus_t bus;
    std::unique_ptr<Watchdog> wdog;

    static constexpr auto path = "/xyz/openbmc_project/watchdog/host0";
    sd_bus* realBus = nullptr;
};

TEST_F(WdogMockTest, ConstructorAppliesDefaultInterval)
{
    make({}, std::nullopt, 5000);
    EXPECT_EQ(5000u, wdog->interval());
}

TEST_F(WdogMockTest, HardResetFailureToBuildMethodIsLogged)
{
    failMethodAppend();
    failSignal();
    make({{Watchdog::Action::HardReset, "reset.target"}});
    wdog->expireAction(Watchdog::Action::HardReset);
    ASSERT_TRUE(wdog->enabled(true));

    // commit<InternalFailure>() cannot reach a logging service here
    try
    {
        wdog->timeOutHandler();
    }
    catch (const sdbusplus::exception_t&)
    {}

    EXPECT_FALSE(wdog->timerEnabled());
}

TEST_F(WdogMockTest, PowerCycleFailureToBuildMethodIsLogged)
{
    failMethodAppend();
    failSignal();
    make({{Watchdog::Action::PowerCycle, "cycle.target"}});
    wdog->expireAction(Watchdog::Action::PowerCycle);
    ASSERT_TRUE(wdog->enabled(true));

    try
    {
        wdog->timeOutHandler();
    }
    catch (const sdbusplus::exception_t&)
    {}

    EXPECT_FALSE(wdog->timerEnabled());
}

TEST_F(WdogMockTest, PowerOffFailureToBuildMethodIsLogged)
{
    failMethodAppend();
    make({{Watchdog::Action::PowerOff, "off.target"}});
    wdog->expireAction(Watchdog::Action::PowerOff);
    ASSERT_TRUE(wdog->enabled(true));

    try
    {
        wdog->timeOutHandler();
    }
    catch (const sdbusplus::exception_t&)
    {}

    EXPECT_FALSE(wdog->timerEnabled());
}

TEST_F(WdogMockTest, TimeoutSignalFailureIsLogged)
{
    failSignal();
    make();
    wdog->expireAction(Watchdog::Action::None);
    ASSERT_TRUE(wdog->enabled(true));

    wdog->timeOutHandler();

    EXPECT_FALSE(wdog->enabled());
}

TEST_F(WdogMockTest, TimeoutStopsStillRunningPreTimeoutTimer)
{
    make();
    wdog->expireAction(Watchdog::Action::None);
    ASSERT_TRUE(wdog->enabled(true));
    wdog->preTimeoutTimer.restartOnce(1h);
    ASSERT_TRUE(wdog->preTimeoutTimer.isEnabled());

    wdog->timeOutHandler();

    EXPECT_FALSE(wdog->preTimeoutTimer.isEnabled());
}

TEST_F(WdogMockTest, PreTimeoutHandlerWhileDisabledStopsBothTimers)
{
    make();
    ASSERT_FALSE(wdog->enabled());
    wdog->preTimeoutTimer.restartOnce(1h);
    wdog->timer.restartOnce(1h);

    wdog->preTimeoutHandler();

    EXPECT_FALSE(wdog->preTimeoutTimer.isEnabled());
    EXPECT_FALSE(wdog->timer.isEnabled());
}

TEST_F(WdogMockTest, PreTimeoutSignalFailureIsLogged)
{
    failSignal();
    make();
    wdog->interval(60000);
    wdog->preTimeoutInterval(1);
    wdog->preTimeoutInterrupt(Watchdog::PreTimeoutInterruptAction::SMI);
    ASSERT_TRUE(wdog->enabled(true));

    wdog->preTimeoutHandler();

    EXPECT_TRUE(wdog->preTimeoutInterruptOccurFlag());
}

} // namespace watchdog
} // namespace phosphor
