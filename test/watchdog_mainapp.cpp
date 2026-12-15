// Runs the daemon entry point (src/mainapp.cpp) in forked children so that
// every command line path of main() is exercised without touching it.
#include <sys/wait.h>
#include <unistd.h>

#include <sdbusplus/bus.hpp>
#include <xyz/openbmc_project/Common/error.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <string>
#include <thread>
#include <vector>

// The daemon entry point is built into this executable unchanged. Included
// before gtest because gtest's FAIL macro clashes with the generated error
// headers. The tests run from a constructor (WDOG_TEST_MODE=tests) and start
// the daemon by re-executing this binary without that variable.
#include "mainapp.cpp"

#include <gtest/gtest.h>

namespace sdbusplus::bus
{
// Interposed so the tests can make the daemon fail with an InternalFailure.
bus_t new_default()
{
    if (std::getenv("WDOG_TEST_INTERNAL_FAILURE"))
    {
        throw sdbusplus::xyz::openbmc_project::Common::Error::InternalFailure();
    }
    // Same as the original implementation
    sd_bus* b = nullptr;
    auto rc = sd_bus_default(&b);
    if (rc < 0)
    {
        throw sdbusplus::exception::SdBusError(-rc, __PRETTY_FUNCTION__);
    }
    return bus_t(b, std::false_type());
}
} // namespace sdbusplus::bus

using namespace std::chrono_literals;

namespace
{

// Runs main() in a child. A child that is still running after the grace
// period is asked to stop with SIGTERM. Returns the wait status.
int runDaemon(std::vector<std::string> args, bool internalFailure = false)
{
    args.insert(args.begin(), "phosphor-watchdog");
    pid_t pid = fork();
    if (pid == 0)
    {
        setenv("WDOG_TEST_MODE", "daemon", 1);
        if (internalFailure)
        {
            setenv("WDOG_TEST_INTERNAL_FAILURE", "1", 1);
        }
        std::vector<char*> argv;
        for (auto& a : args)
        {
            argv.push_back(a.data());
        }
        argv.push_back(nullptr);
        execv("/proc/self/exe", argv.data());
        _exit(127);
    }

    int status = 0;
    for (int i = 0; i < 150; ++i)
    {
        if (waitpid(pid, &status, WNOHANG) == pid)
        {
            return status;
        }
        std::this_thread::sleep_for(10ms);
    }
    kill(pid, SIGTERM);
    waitpid(pid, &status, 0);
    return status;
}

// Answers every call made to xyz.openbmc_project.Logging so that
// commit<InternalFailure>() succeeds
class FakeLogging
{
  public:
    FakeLogging()
    {
        std::atomic<bool> ready{false};
        worker = std::thread([this, &ready] {
            auto b = sdbusplus::bus::new_default();
            b.request_name("xyz.openbmc_project.Logging");
            sdbusplus::bus::match_t match(
                b,
                "type='method_call',destination='xyz.openbmc_project.Logging'",
                [](sdbusplus::message::message& m) {
                    auto reply = m.new_method_return();
                    reply.append(uint32_t{1});
                    reply.method_return();
                });
            ready = true;
            while (!stop)
            {
                while (b.process_discard())
                {}
                std::this_thread::sleep_for(2ms);
            }
        });
        while (!ready)
        {
            std::this_thread::sleep_for(2ms);
        }
    }

    ~FakeLogging()
    {
        stop = true;
        worker.join();
    }

  private:
    std::atomic<bool> stop{false};
    std::thread worker;
};

constexpr auto hardReset =
    "xyz.openbmc_project.State.Watchdog.Action.HardReset";
constexpr auto actionNone = "xyz.openbmc_project.State.Watchdog.Action.None";
constexpr auto objPath = "/xyz/openbmc_project/state/watchdog/host0";

} // namespace

TEST(MainApp, MissingRequiredOptionsFails)
{
    int status = runDaemon({});
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_NE(0, WEXITSTATUS(status));
}

TEST(MainApp, ActionTargetWithoutSeparatorFails)
{
    int status =
        runDaemon({"-p", objPath, "-s", "xyz.openbmc_project.Test.WdogA", "-a",
                   "NoSeparator"});
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(1, WEXITSTATUS(status));
}

TEST(MainApp, ActionTargetWithBadActionFails)
{
    int status =
        runDaemon({"-p", objPath, "-s", "xyz.openbmc_project.Test.WdogB", "-a",
                   "NotAnAction=foo.target"});
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(1, WEXITSTATUS(status));
}

TEST(MainApp, DuplicateActionTargetFails)
{
    std::string a = std::string(hardReset) + "=a.target";
    std::string b = std::string(hardReset) + "=b.target";
    int status =
        runDaemon({"-p", objPath, "-s", "xyz.openbmc_project.Test.WdogC", "-a",
                   a, "-a", b});
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(1, WEXITSTATUS(status));
}

TEST(MainApp, LegacyTargetConflictsWithActionTargetFails)
{
    std::string a = std::string(hardReset) + "=a.target";
    int status =
        runDaemon({"-p", objPath, "-s", "xyz.openbmc_project.Test.WdogD", "-t",
                   "legacy.target", "-a", a});
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(1, WEXITSTATUS(status));
}

TEST(MainApp, BadFallbackActionFails)
{
    int status =
        runDaemon({"-p", objPath, "-s", "xyz.openbmc_project.Test.WdogE", "-f",
                   "NotAnAction", "-i", "1000"});
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(1, WEXITSTATUS(status));
}

TEST(MainApp, FallbackIntervalWithoutActionFails)
{
    int status = runDaemon(
        {"-p", objPath, "-s", "xyz.openbmc_project.Test.WdogF", "-i", "1000"});
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_NE(0, WEXITSTATUS(status));
}

TEST(MainApp, RunsWithMinimalOptionsUntilSigterm)
{
    int status =
        runDaemon({"-p", objPath, "-s", "xyz.openbmc_project.Test.WdogG"});
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(0, WEXITSTATUS(status));
}

TEST(MainApp, RunsWithAllOptionsUntilSigterm)
{
    std::string a = std::string(actionNone) + "=none.target";
    int status = runDaemon(
        {"-p", objPath, "-s", "xyz.openbmc_project.Test.WdogH", "-c", "-t",
         "legacy.target", "-a", a, "-f", hardReset, "-i", "1000", "-e", "-w",
         "-m", "500", "-d", "2000"});
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(0, WEXITSTATUS(status));
}

TEST(MainApp, InternalFailureCommitsErrorAndTerminates)
{
    FakeLogging logging;
    int status = runDaemon(
        {"-p", objPath, "-s", "xyz.openbmc_project.Test.WdogI"}, true);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(42, WEXITSTATUS(status));
}

// Runs before main() (static initialization): either the gtest suite or the
// daemon itself
static int wdogTestEntry()
{
    const char* mode = std::getenv("WDOG_TEST_MODE");
    if (!mode)
    {
        return 0;
    }
    if (std::string(mode) == "tests")
    {
        int argc = 1;
        char name[] = "watchdog_mainapp";
        char* argv[] = {name, nullptr};
        ::testing::InitGoogleTest(&argc, argv);
        exit(RUN_ALL_TESTS());
    }
    // main() ends in std::terminate() after an InternalFailure. exit()
    // flushes the coverage data.
    std::set_terminate([] {
        std::cerr << "terminate handler reached" << std::endl;
        exit(42);
    });
    return 0;
}

// Defined last so that all tests are registered before it runs
static const int wdogTestEntryRun = wdogTestEntry();
