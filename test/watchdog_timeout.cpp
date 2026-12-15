#include "watchdog.hpp"

#include <sdbusplus/bus.hpp>
#include <sdeventplus/event.hpp>

#include <atomic>
#include <chrono>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

namespace phosphor
{
namespace watchdog
{

using namespace std::chrono;
using namespace std::chrono_literals;

class WdogTimeoutTest : public ::testing::Test
{
  public:
    WdogTimeoutTest() :
        event(sdeventplus::Event::get_default()),
        bus(sdbusplus::bus::new_default())
    {}

    void make(const char* path, Watchdog::ActionTargetMap targets = {},
              std::optional<Watchdog::Fallback> fallback = std::nullopt,
              bool exitAfterTimeout = false)
    {
        wdog.reset();
        wdog = std::make_unique<Watchdog>(bus, path, event, std::move(targets),
                                          std::move(fallback), 0, 0,
                                          exitAfterTimeout);
    }

    // Runs the event loop until the main timer stops or the budget is spent
    void runWhileTimerEnabled(int maxIterations = 300)
    {
        for (int i = 0; i < maxIterations && wdog->timerEnabled(); ++i)
        {
            event.run(10ms);
        }
    }

    template <typename Pred>
    void runUntil(Pred pred, int maxIterations = 300)
    {
        for (int i = 0; i < maxIterations && !pred(); ++i)
        {
            event.run(10ms);
        }
    }

    sdeventplus::Event event;
    sdbusplus::bus_t bus;
    std::unique_ptr<Watchdog> wdog;

    static constexpr auto path = "/xyz/openbmc_project/watchdog/host0";
};

TEST_F(WdogTimeoutTest, HardResetWithTargetExpires)
{
    make(path, {{Watchdog::Action::HardReset, "reset.target"}});
    wdog->expireAction(Watchdog::Action::HardReset);
    wdog->interval(50);
    ASSERT_TRUE(wdog->enabled(true));

    runWhileTimerEnabled();

    EXPECT_FALSE(wdog->timerEnabled());
    EXPECT_TRUE(wdog->timerExpired());
    EXPECT_EQ(0, wdog->timeRemaining());
}

TEST_F(WdogTimeoutTest, PowerOffWithTargetExpires)
{
    make(path, {{Watchdog::Action::PowerOff, "off.target"}});
    wdog->expireAction(Watchdog::Action::PowerOff);
    wdog->interval(50);
    ASSERT_TRUE(wdog->enabled(true));

    runWhileTimerEnabled();

    EXPECT_FALSE(wdog->timerEnabled());
    EXPECT_TRUE(wdog->timerExpired());
}

TEST_F(WdogTimeoutTest, PowerCycleWithTargetExpires)
{
    make(path, {{Watchdog::Action::PowerCycle, "cycle.target"}});
    wdog->expireAction(Watchdog::Action::PowerCycle);
    wdog->interval(50);
    ASSERT_TRUE(wdog->enabled(true));

    runWhileTimerEnabled();

    EXPECT_FALSE(wdog->timerEnabled());
    EXPECT_TRUE(wdog->timerExpired());
}

TEST_F(WdogTimeoutTest, NoneActionWithTargetExpires)
{
    make(path, {{Watchdog::Action::None, "none.target"}});
    wdog->expireAction(Watchdog::Action::None);
    wdog->interval(50);
    ASSERT_TRUE(wdog->enabled(true));

    runWhileTimerEnabled();

    EXPECT_FALSE(wdog->timerEnabled());
    EXPECT_TRUE(wdog->timerExpired());
}

TEST_F(WdogTimeoutTest, ExpiredTimerUseIsRecordedForEveryUse)
{
    const Watchdog::TimerUse uses[] = {
        Watchdog::TimerUse::BIOSFRB2, Watchdog::TimerUse::BIOSPOST,
        Watchdog::TimerUse::OSLoad, Watchdog::TimerUse::SMSOS,
        Watchdog::TimerUse::OEM};
    for (auto use : uses)
    {
        make(path);
        wdog->expireAction(Watchdog::Action::None);
        wdog->currentTimerUse(use);
        wdog->interval(30);
        ASSERT_TRUE(wdog->enabled(true));

        runWhileTimerEnabled();

        EXPECT_EQ(use, wdog->expiredTimerUse());
        EXPECT_FALSE(wdog->timerEnabled());
    }
}

TEST_F(WdogTimeoutTest, ExitAfterTimeoutStopsEventLoop)
{
    make(path, {}, std::nullopt, true);
    wdog->expireAction(Watchdog::Action::None);
    wdog->interval(30);
    ASSERT_TRUE(wdog->enabled(true));

    EXPECT_EQ(0, event.loop());
    EXPECT_FALSE(wdog->enabled());
    EXPECT_FALSE(wdog->timerEnabled());
}

TEST_F(WdogTimeoutTest, TimeoutWithAlwaysFallbackRearms)
{
    Watchdog::Fallback fb{Watchdog::Action::PowerOff, 2000, true};
    make(path, {}, fb);
    wdog->interval(30);
    ASSERT_TRUE(wdog->enabled(true));

    runUntil([&] { return wdog->timeRemaining() > 100; });

    EXPECT_FALSE(wdog->enabled());
    EXPECT_TRUE(wdog->timerEnabled());
    EXPECT_GT(wdog->timeRemaining(), 100u);
}

TEST_F(WdogTimeoutTest, HostInstanceFromObjectPathVariants)
{
    const char* paths[] = {
        "/xyz/openbmc_project/watchdog/host1",
        "/xyz/openbmc_project/watchdog/Host2",
        "/xyz/openbmc_project/watchdog/host",
        "/xyz/openbmc_project/watchdog/hostabc",
        "/xyz/openbmc_project/watchdog/other",
    };
    for (const char* p : paths)
    {
        make(p, {{Watchdog::Action::HardReset, "reset.target"}});
        wdog->expireAction(Watchdog::Action::HardReset);
        wdog->interval(30);
        ASSERT_TRUE(wdog->enabled(true)) << p;

        runWhileTimerEnabled();

        EXPECT_FALSE(wdog->timerEnabled()) << p;
        EXPECT_TRUE(wdog->timerExpired()) << p;
    }
}

TEST_F(WdogTimeoutTest, PowerOffHostStateDisablesEnabledWatchdog)
{
    make(path);
    wdog->interval(5000);
    ASSERT_TRUE(wdog->enabled(true));
    ASSERT_TRUE(wdog->timerEnabled());

    wdog->powerStateChangedHandler(
        {{"CurrentHostState",
          std::string("xyz.openbmc_project.State.Host.HostState.Off")}});

    EXPECT_FALSE(wdog->enabled());
    EXPECT_FALSE(wdog->timerEnabled());
}

TEST_F(WdogTimeoutTest, OtherHostStateKeepsWatchdogEnabled)
{
    make(path);
    wdog->interval(5000);
    ASSERT_TRUE(wdog->enabled(true));

    wdog->powerStateChangedHandler(
        {{"CurrentHostState",
          std::string("xyz.openbmc_project.State.Host.HostState.Running")}});
    EXPECT_TRUE(wdog->enabled());

    wdog->powerStateChangedHandler(
        {{"SomethingElse",
          std::string("xyz.openbmc_project.State.Host.HostState.Off")}});
    EXPECT_TRUE(wdog->enabled());
    EXPECT_TRUE(wdog->timerEnabled());
}

TEST_F(WdogTimeoutTest, OffHostStateWhileDisabledIsIgnored)
{
    make(path);
    EXPECT_FALSE(wdog->enabled());

    wdog->powerStateChangedHandler(
        {{"CurrentHostState",
          std::string("xyz.openbmc_project.State.Host.HostState.Off")}});

    EXPECT_FALSE(wdog->enabled());
    EXPECT_FALSE(wdog->timerEnabled());
}

TEST_F(WdogTimeoutTest, ResetTimeRemainingWithEnableStartsWatchdog)
{
    make(path);
    wdog->interval(5000);
    EXPECT_FALSE(wdog->enabled());

    wdog->resetTimeRemaining(true);

    EXPECT_TRUE(wdog->enabled());
    EXPECT_TRUE(wdog->timerEnabled());
    EXPECT_GT(wdog->timeRemaining(), 4000u);
    EXPECT_FALSE(wdog->preTimeoutInterruptOccurFlag());
}

TEST_F(WdogTimeoutTest, ResetTimeRemainingWithoutEnableRestoresInterval)
{
    make(path);
    wdog->interval(5000);
    ASSERT_TRUE(wdog->enabled(true));
    wdog->timeRemaining(1000);
    EXPECT_LE(wdog->timeRemaining(), 1000u);

    wdog->resetTimeRemaining(false);

    EXPECT_GT(wdog->timeRemaining(), 4000u);
    EXPECT_TRUE(wdog->enabled());
}

TEST_F(WdogTimeoutTest, ResetTimeRemainingWithoutEnableOnDisabledIsNoop)
{
    make(path);
    wdog->interval(5000);

    wdog->resetTimeRemaining(false);

    EXPECT_FALSE(wdog->enabled());
    EXPECT_FALSE(wdog->timerEnabled());
    EXPECT_EQ(0, wdog->timeRemaining());
}

class PreTimeoutParamTest :
    public WdogTimeoutTest,
    public ::testing::WithParamInterface<Watchdog::PreTimeoutInterruptAction>
{};

TEST_P(PreTimeoutParamTest, PreTimeoutInterruptFiresBeforeExpiry)
{
    make(path);
    wdog->expireAction(Watchdog::Action::None);
    wdog->interval(3000);
    wdog->preTimeoutInterval(2);
    wdog->preTimeoutInterrupt(GetParam());
    ASSERT_TRUE(wdog->enabled(true));
    EXPECT_FALSE(wdog->preTimeoutInterruptOccurFlag());

    runUntil([&] { return wdog->preTimeoutInterruptOccurFlag(); }, 400);

    EXPECT_TRUE(wdog->preTimeoutInterruptOccurFlag());
    EXPECT_TRUE(wdog->enabled());
    EXPECT_TRUE(wdog->timerEnabled());
}

INSTANTIATE_TEST_SUITE_P(
    Actions, PreTimeoutParamTest,
    ::testing::Values(Watchdog::PreTimeoutInterruptAction::SMI,
                      Watchdog::PreTimeoutInterruptAction::NMI,
                      Watchdog::PreTimeoutInterruptAction::MI));

TEST_F(WdogTimeoutTest, NoneInterruptNeverSetsOccurFlag)
{
    make(path);
    wdog->expireAction(Watchdog::Action::None);
    wdog->interval(1500);
    wdog->preTimeoutInterval(1);
    wdog->preTimeoutInterrupt(Watchdog::PreTimeoutInterruptAction::None);
    ASSERT_TRUE(wdog->enabled(true));

    runWhileTimerEnabled(400);

    EXPECT_FALSE(wdog->preTimeoutInterruptOccurFlag());
    EXPECT_FALSE(wdog->timerEnabled());
}

TEST_F(WdogTimeoutTest, NarrowPreTimeoutWindowIsDeliveredAtExpiry)
{
    make(path);
    wdog->expireAction(Watchdog::Action::None);
    wdog->interval(1000);
    wdog->preTimeoutInterval(1);
    wdog->preTimeoutInterrupt(Watchdog::PreTimeoutInterruptAction::SMI);
    ASSERT_TRUE(wdog->enabled(true));
    EXPECT_FALSE(wdog->preTimeoutInterruptOccurFlag());

    runWhileTimerEnabled(400);

    EXPECT_TRUE(wdog->preTimeoutInterruptOccurFlag());
    EXPECT_FALSE(wdog->timerEnabled());
    EXPECT_FALSE(wdog->enabled());
}

TEST_F(WdogTimeoutTest, TimeRemainingRearmsPreTimeoutTimer)
{
    make(path);
    wdog->interval(5000);
    wdog->preTimeoutInterval(1);
    wdog->preTimeoutInterrupt(Watchdog::PreTimeoutInterruptAction::SMI);
    ASSERT_TRUE(wdog->enabled(true));

    EXPECT_EQ(3000u, wdog->timeRemaining(3000));
    EXPECT_FALSE(wdog->preTimeoutInterruptOccurFlag());

    // Remaining time not exceeding the pre-timeout window cancels the arm
    EXPECT_EQ(500u, wdog->timeRemaining(500));
    EXPECT_TRUE(wdog->timerEnabled());
}

TEST_F(WdogTimeoutTest, DisableCancelsPendingPreTimeout)
{
    make(path);
    wdog->interval(5000);
    wdog->preTimeoutInterval(1);
    wdog->preTimeoutInterrupt(Watchdog::PreTimeoutInterruptAction::NMI);
    ASSERT_TRUE(wdog->enabled(true));

    EXPECT_FALSE(wdog->enabled(false));

    EXPECT_FALSE(wdog->timerEnabled());
    EXPECT_FALSE(wdog->preTimeoutInterruptOccurFlag());
}

TEST_F(WdogTimeoutTest, ReservedActionTakesDefaultBranchWithoutTarget)
{
    make(path);
    wdog->expireAction(static_cast<Watchdog::Action>(0x7f));
    wdog->interval(30);
    ASSERT_TRUE(wdog->enabled(true));

    runWhileTimerEnabled();

    EXPECT_FALSE(wdog->timerEnabled());
    EXPECT_TRUE(wdog->timerExpired());
}

TEST_F(WdogTimeoutTest, ReservedTimerUseTakesDefaultBranch)
{
    make(path);
    wdog->expireAction(Watchdog::Action::None);
    wdog->currentTimerUse(static_cast<Watchdog::TimerUse>(0x7f));
    wdog->interval(30);
    ASSERT_TRUE(wdog->enabled(true));

    runWhileTimerEnabled();

    EXPECT_FALSE(wdog->timerEnabled());
    EXPECT_TRUE(wdog->timerExpired());
    EXPECT_EQ(static_cast<Watchdog::TimerUse>(0x7f), wdog->expiredTimerUse());
}

TEST_F(WdogTimeoutTest, ReservedPreTimeoutInterruptStillSetsOccurFlag)
{
    make(path);
    wdog->expireAction(Watchdog::Action::None);
    wdog->interval(3000);
    wdog->preTimeoutInterval(2);
    wdog->preTimeoutInterrupt(
        static_cast<Watchdog::PreTimeoutInterruptAction>(0x7f));
    ASSERT_TRUE(wdog->enabled(true));

    runUntil([&] { return wdog->preTimeoutInterruptOccurFlag(); }, 400);

    EXPECT_TRUE(wdog->preTimeoutInterruptOccurFlag());
}

TEST_F(WdogTimeoutTest, HostOffSignalFromAnotherConnectionDisablesWatchdog)
{
    make(path);
    wdog->interval(5000);
    ASSERT_TRUE(wdog->enabled(true));

    auto sender = sdbusplus::bus::new_default();
    auto sig = sender.new_signal("/xyz/openbmc_project/state/host0",
                                 "org.freedesktop.DBus.Properties",
                                 "PropertiesChanged");
    std::map<std::string, std::variant<std::string>> changed{
        {"CurrentHostState",
         std::string("xyz.openbmc_project.State.Host.HostState.Off")}};
    std::vector<std::string> invalidated;
    sig.append("xyz.openbmc_project.State.Host", changed, invalidated);
    sig.signal_send();

    for (int i = 0; i < 100 && wdog->enabled(); ++i)
    {
        while (bus.process_discard())
        {}
        std::this_thread::sleep_for(10ms);
    }

    EXPECT_FALSE(wdog->enabled());
    EXPECT_FALSE(wdog->timerEnabled());
}

class FakeHostServices
{
  public:
    explicit FakeHostServices(std::vector<std::string> names)
    {
        std::promise<void> ready;
        auto readyFuture = ready.get_future();
        worker = std::thread([this, names = std::move(names),
                              ready = std::move(ready)]() mutable {
            auto b = sdbusplus::bus::new_default();
            std::vector<sdbusplus::bus::match_t> matches;
            for (const auto& name : names)
            {
                b.request_name(name.c_str());
                matches.emplace_back(
                    b, "type='method_call',destination='" + name + "'",
                    [this](sdbusplus::message::message& m) {
                        ++calls;
                        auto reply = m.new_method_return();
                        reply.method_return();
                    });
            }
            ready.set_value();
            while (!stop)
            {
                while (b.process_discard())
                {}
                std::this_thread::sleep_for(2ms);
            }
        });
        readyFuture.wait();
    }

    ~FakeHostServices()
    {
        stop = true;
        worker.join();
    }

    std::atomic<int> calls{0};

  private:
    std::atomic<bool> stop{false};
    std::thread worker;
};

TEST_F(WdogTimeoutTest, HardResetWithReachableServicesCompletesAndDisables)
{
    FakeHostServices services({"xyz.openbmc_project.Control.Host.RestartCause",
                               "xyz.openbmc_project.State.Host"});
    make(path, {{Watchdog::Action::HardReset, "reset.target"}});
    wdog->expireAction(Watchdog::Action::HardReset);
    wdog->interval(50);
    ASSERT_TRUE(wdog->enabled(true));

    runWhileTimerEnabled();

    EXPECT_FALSE(wdog->enabled());
    EXPECT_GE(services.calls.load(), 2);
}

TEST_F(WdogTimeoutTest, PowerCycleWithReachableServicesCompletesAndDisables)
{
    FakeHostServices services({"xyz.openbmc_project.Control.Host.RestartCause",
                               "xyz.openbmc_project.State.Chassis"});
    make(path, {{Watchdog::Action::PowerCycle, "cycle.target"}});
    wdog->expireAction(Watchdog::Action::PowerCycle);
    wdog->interval(50);
    ASSERT_TRUE(wdog->enabled(true));

    runWhileTimerEnabled();

    EXPECT_FALSE(wdog->enabled());
    EXPECT_GE(services.calls.load(), 2);
}

TEST_F(WdogTimeoutTest, NoneActionWithReachableChassisSkipsRestartCause)
{
    FakeHostServices services({"xyz.openbmc_project.State.Chassis"});
    make(path, {{Watchdog::Action::None, "none.target"}});
    wdog->expireAction(Watchdog::Action::None);
    wdog->interval(50);
    ASSERT_TRUE(wdog->enabled(true));

    runWhileTimerEnabled();

    EXPECT_FALSE(wdog->enabled());
    EXPECT_EQ(1, services.calls.load());
}

TEST_F(WdogTimeoutTest, NmiPreTimeoutWithReachableServiceCallsNmi)
{
    FakeHostServices services({"xyz.openbmc_project.Control.Host.NMI"});
    make(path);
    wdog->expireAction(Watchdog::Action::None);
    wdog->interval(3000);
    wdog->preTimeoutInterval(2);
    wdog->preTimeoutInterrupt(Watchdog::PreTimeoutInterruptAction::NMI);
    ASSERT_TRUE(wdog->enabled(true));

    runUntil([&] { return wdog->preTimeoutInterruptOccurFlag(); }, 400);

    EXPECT_TRUE(wdog->preTimeoutInterruptOccurFlag());
    EXPECT_EQ(1, services.calls.load());
}

TEST_F(WdogTimeoutTest, FallbackExpiryWithPreTimeoutConfiguredStopsTimers)
{
    Watchdog::Fallback fb{Watchdog::Action::PowerOff, 300, false};
    make(path, {}, fb);
    wdog->interval(50);
    wdog->preTimeoutInterval(1);
    wdog->preTimeoutInterrupt(Watchdog::PreTimeoutInterruptAction::SMI);
    ASSERT_TRUE(wdog->enabled(true));

    runUntil([&] { return wdog->timeRemaining() > 100; });
    ASSERT_FALSE(wdog->enabled());
    ASSERT_TRUE(wdog->timerEnabled());
    wdog->preTimeoutInterruptOccurFlag(false);

    runWhileTimerEnabled();

    EXPECT_FALSE(wdog->timerEnabled());
    EXPECT_TRUE(wdog->timerExpired());
    EXPECT_FALSE(wdog->enabled());
    EXPECT_FALSE(wdog->preTimeoutInterruptOccurFlag());
}

} // namespace watchdog
} // namespace phosphor
