#include "app/Registration.h"
#include <cstdio>
#include <stdexcept>

namespace
{
void Check(bool condition, const char *message)
{
    if (!condition)
        throw std::runtime_error(message);
}

struct TestScene final : Scene
{
    TestScene(std::string name, int &loads)
        : Scene(SceneConfig{.name = std::move(name), .build = [&loads](Scene &) { ++loads; }})
    {
    }
};

class RecordingPass final : public RenderPass
{
  public:
    RecordingPass(std::string &events, const char *label, const RenderPass *source = nullptr)
        : RenderPass(label), events_(events), source_(source)
    {
    }
    ~RecordingPass() override { events_ += "-" + Name(); }
    void Initialize(RenderContext &ctx) override
    {
        Check(ctx.pass == this, "Initialize identity");
        events_ += "+" + Name();
    }
    void Execute(RenderContext &ctx) override
    {
        Check(ctx.pass == this, "Execute identity");
        if (source_)
            Check(&ctx.Queue().Find<RecordingPass>() == source_, "Trace dependency");
        events_ += Name();
    }

  private:
    std::string &events_;
    const RenderPass *source_;
};

struct RetryPass final : RenderPass
{
    RetryPass() : RenderPass("Retry") {}
    int attempts = 0;
    int executions = 0;
    void Initialize(RenderContext &) override
    {
        if (++attempts == 1)
            throw std::runtime_error("Test initialization failure");
    }
    void Execute(RenderContext &) override { ++executions; }
};

struct TestPipeline final : Pipeline
{
    int preparations = 0;
    void PrepareQueue(Passes &) override { ++preparations; }
};
}

int main()
try
{
    int firstLoads = 0, secondLoads = 0;
    std::string events;
    {
        TestScene first("first", firstLoads), second("second", secondLoads);
        TestScene sameName("second", secondLoads);
        int attempts = 0;
        Scene failed(SceneConfig{.name = "failed",
                                 .build = [&attempts](Scene &)
                                 {
                                     ++attempts;
                                     throw std::runtime_error("failed to load");
                                 }});
        RecordingPass trace(events, "T"), compose(events, "C", &trace), extra(events, "X");
        TestPipeline pipeline;
        pipeline.AddPass(trace);
        pipeline.AddPass(compose);
        Registration registration;
        registration.RegisterScene(first);
        registration.RegisterScene(second);
        registration.RegisterScene(failed);
        registration.RegisterPipeline(pipeline);
        Check(firstLoads == 0 && secondLoads == 0, "Eager load");
        Check(&registration.SelectScene("second") == &pipeline && &pipeline.Scene() == &second, "Scene identity");
        pipeline.Scene().Initialize();
        pipeline.Scene().Initialize();
        Check(firstLoads == 0 && secondLoads == 1, "Lazy load");
        int failures = 0;
        for (int i = 0; i < 2; ++i)
            try
            {
                registration.SelectScene("failed").Scene().Initialize();
            }
            catch (const std::runtime_error &)
            {
                ++failures;
            }
        Check(failures == 2 && attempts == 1 && !failed.initialized, "Partial scene reused");
        registration.SelectScene("second");
        int duplicates = 0;
        try
        {
            registration.RegisterScene(sameName);
        }
        catch (const std::invalid_argument &)
        {
            ++duplicates;
        }
        try
        {
            registration.RegisterScene(first);
        }
        catch (const std::invalid_argument &)
        {
            ++duplicates;
        }
        try
        {
            registration.RegisterPipeline(pipeline);
        }
        catch (const std::invalid_argument &)
        {
            ++duplicates;
        }
        try
        {
            pipeline.AddPass(trace);
        }
        catch (const std::runtime_error &)
        {
            ++duplicates;
        }
        Check(duplicates == 4, "Duplicate acceptance");
        pipeline.Execute();
        pipeline.Execute();
        Check(events == "+T+CTCTC" && pipeline.preparations == 1, "Repeated initialization or bad order");
        pipeline.AddPass(extra);
        pipeline.Execute();
        Check(events == "+T+CTCTC+XTCX" && pipeline.preparations == 2, "Added pass or revision ignored");
        pipeline.GetPasses().MoveBefore(extra, compose);
        pipeline.Execute();
        Check(events == "+T+CTCTC+XTCXTXC" && pipeline.preparations == 3,
              "Pass reordering or repeated initialization");
        Check(pipeline.GetPasses().Remove(extra), "Failed to remove a registered pass");
        pipeline.Execute();
        Check(events == "+T+CTCTC+XTCXTXCTC" && pipeline.preparations == 4, "Removed pass still executed");
        registration.SelectScene().Scene().Initialize();
        Check(firstLoads == 1 && &pipeline.Scene() == &first, "Default scene");
    }
    Check(events.ends_with("-X-C-T"), "Release order");
    RetryPass retry;
    TestPipeline retryPipeline;
    retryPipeline.AddPass(retry);
    RenderContext ctx{};
    bool reported = false;
    try
    {
        retryPipeline.Execute(ctx);
    }
    catch (const std::runtime_error &error)
    {
        reported = std::string_view(error.what()).find("Retry") != std::string_view::npos;
    }
    Check(reported && !ctx.pass && retry.executions == 0, "Initialization failure or stale pass");
    retryPipeline.Execute(ctx);
    retryPipeline.Execute(ctx);
    Check(retry.attempts == 2 && retry.executions == 2 && !ctx.pass, "Failed pipeline recovery");
    std::puts("Registration checks passed");
}
catch (const std::exception &error)
{
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
