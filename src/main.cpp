#include "app/Application.h"
#include "examples/DemoScene.h"
#include "examples/HybridDemo.h"
#include "examples/SplatScene.h"
#include "examples/FastVrrtGraph.h"

int main(int argc, char **argv)
try
{
    GraphicsSession graphics;
    auto options = LaunchOptions::Parse(argc, argv);
    HybridDemo hybrid{"hybrid-demo"};
    HybridDemo alternate{"hybrid-demo-b"};
    SplatScene splats{options.ply};
    DemoScene demo;
    preset::BistroExteriorScene exterior;
    preset::BistroInteriorScene interior;
    MovingPanelScene panel;
    preset::HybridGardenScene garden;
    preset::BistroAngelScene angel;

    SkyPass sky;
    GeometryPass geometry;
    GaussianPass gaussian;
    CachedPathTracingPass trace;
    NrdSignalPass signals{trace.Lighting()};
    NrdDenoiserPass nrd;
    CachedLightingComposePass compose{trace};
    GlassTransportPass glass{trace};
    GaussianCompositePass composite;
    FastTaaPass taa;
    DebugOverlayPass debugViews;
    DiagnosticViewPass inspect{trace};

    FastVrrtPipeline fastVrrt;
    fastVrrt.AddPass(sky);
    fastVrrt.AddPass(geometry);
    fastVrrt.AddPass(gaussian);
    fastVrrt.AddPass(trace);
    fastVrrt.AddPass(signals);
    fastVrrt.AddPass(nrd);
    fastVrrt.AddPass(compose);
    fastVrrt.AddPass(glass);
    fastVrrt.AddPass(composite);
    fastVrrt.AddPass(taa);
    fastVrrt.AddPass(debugViews);
    fastVrrt.AddPass(inspect);

    const bool hasPly = !options.ply.empty();
    Application app{graphics, std::move(options)};
    app.RegisterScene(hybrid);
    app.RegisterScene(alternate);
    if (hasPly)
        app.RegisterScene(splats);
    app.RegisterScene(demo);
    app.RegisterScene(exterior);
    app.RegisterScene(interior);
    app.RegisterScene(panel);
    app.RegisterScene(garden);
    app.RegisterScene(angel);
    app.RegisterPipeline(fastVrrt);
    return app.Run();
}
catch (const std::exception &error)
{
    std::fprintf(stderr, "[fatal] %s\n", error.what());
    return 1;
}
