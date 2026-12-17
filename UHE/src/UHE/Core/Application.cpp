#include "uhepch.h"
#include "Application.h"
#include <GLFW/glfw3.h>
#include <stb_image_write.h>
#include "UHE/Audio/AudioEngine.h"
#include "UHE/Core/CrashHandler.h"
#include "UHE/Core/Log.h"
#include "UHE/Core/SystemInfo.h"
#include "UHE/Debug/RenderDoc.h"
#include "UHE/Physics/PhysicsSystem3D.h"
#include "UHE/Renderer/PostProcess.h"
#include "UHE/Renderer/RHISelfTest.h"
#include "UHE/Renderer/Renderer.h"
#include "UHE/Renderer/Renderer2D.h"
#include "UHE/Renderer/ShaderCache.h"
#include "UHE/Renderer/UIRenderer.h"
#include "UHE/Renderer3D/Renderer3D.h"
#include "UHE/Renderer3D/SceneRenderer.h"
#include "UHE/Scripting/ScriptEngine.h"
#include "input.h"

namespace UHE
{

#define BIND_EVENT_FN(x) std::bind(&Application::x, this, std::placeholders::_1)

Application* Application::s_instance = nullptr;

Application::Application(const std::string& name) : Application(name, WindowProps(name)) {}

Application::Application(const std::string& name, const WindowProps& window)
{
    UHE_PROFILE_FUNCTION();
    UHE_CORE_ASSERT(!s_instance, "Application already exists!");
    // First, so that a crash in anything after it, device creation included, leaves a report.
    CrashHandler::Install(Log::GetLogDirectory());
    // Before any Vulkan object exists: RenderDoc hooks instance creation.
    RenderDoc::Init();
    // Before any layer exists: ImGui reads it to skip its .ini, so a
    // captured frame never depends on a layout saved on this machine.
    m_Capture = CaptureSettings::FromEnvironment();
    if (m_Capture.CaptureFrame)
        UHE_CORE_INFO("[CAPTURE] frame {0} -> {1}", *m_Capture.CaptureFrame, m_Capture.CapturePath);
    if (m_Capture.FixedTimestep)
        UHE_CORE_INFO("[CAPTURE] fixed timestep {0} s", *m_Capture.FixedTimestep);

    s_instance = this;
    m_Window = std::unique_ptr<Window>(Window::Create(window));
    m_Window->SetEventCallback(BIND_EVENT_FN(OnEvent));
    m_Window->SetVSync(false);

    Renderer::Init();
    ReportSystem(&Renderer::GetDevice().GetLimits());
    Renderer2D::Init();
    Renderer3D::Init();
    Physics::PhysicsSystem3D::Init();
    Audio::AudioEngine::Init();
    // One VM for the process, on the main thread: a Lua state is not
    // thread-safe and every script call happens from a scene step.
    ScriptEngine::Get().Init();

    m_ImGuiLayer = ImGuiLayer::Create();
    PushOverlay(m_ImGuiLayer);

    // UHE_RHI_SELFTEST: exercise the RHI core on this device before the first
    // frame (issue #30); "exit" stops the app after it, failing on a failure.
    if (const char* selfTest = std::getenv("UHE_RHI_SELFTEST");
        selfTest != nullptr && *selfTest != '\0' && std::string_view(selfTest) != "0")
    {
        m_SelfTestResult = RunRHISelfTest(Renderer::GetDevice());
        m_SelfTestExit = std::string_view(selfTest) == "exit";
        // Then the part that needs real frames (async compute through the frame graph).
        m_SelfTestFrames = std::make_unique<RHISelfTestFrames>(Renderer::GetDevice());
    }
}

Application::~Application()
{
    Renderer::GetDevice().WaitIdle();
    Renderer::GetDevice().ResetCommandBuffers();
    m_LayerStack.Clear();
    ScriptEngine::Get().Shutdown();
    Audio::AudioEngine::Shutdown();
    Physics::PhysicsSystem3D::Shutdown();
    PostProcess::Shutdown();
    SceneRenderer::Shutdown();
    UIRenderer::Shutdown();
    Renderer3D::Shutdown();
    Renderer2D::Shutdown();
    Renderer::Shutdown();
}

void Application::PushLayer(Layer* layer)
{
    m_LayerStack.PushLayer(layer);
    layer->OnAttach();
}

void Application::PushOverlay(Layer* layer)
{
    m_LayerStack.PushOverlay(layer);
    layer->OnAttach();
}

void Application::Close()
{
    m_Running = false;
}

// bool Application::OnWindowResize(WindowResizeEvent& e)
//{
//	// Update the OpenGL viewport immediately
//	glViewport(0, 0, (int)e.GetWidth(), (int)e.GetHeight());
//	UHE_CORE_INFO("Window resized: {0}, {1}", e.GetWidth(), e.GetHeight());
//	// return false so other layers may also handle the event if needed
//	return false;
// }

void Application::OnEvent(Event& e)
{
    EventDispatcher dispatcher(e);
    dispatcher.Dispatch<WindowCloseEvent>(BIND_EVENT_FN(OnWindowClose));
    dispatcher.Dispatch<WindowResizeEvent>(BIND_EVENT_FN(OnWindowResize)); // <-- add dispatch

    // UHE_CORE_TRACE("{0}", e.ToString());

    for (auto it = m_LayerStack.end(); it != m_LayerStack.begin();)
    {
        (*--it)->OnEvent(e);
        if (e.Handled)
            break;
    }
};

/*OnWindowResize(WindowResizeEvent& e);*/

void Application::Run()
{
    // Dispatch an initial resize event to set up the viewport and camera
    {

        int width = m_Window->GetWidth();
        int height = m_Window->GetHeight();
        WindowResizeEvent e(width, height);
        OnEvent(e);
    }

    // The first frame's delta starts here, not at glfwInit: loading time is not
    // simulation time.
    m_LastFrameTime = glfwGetTime();

    u64 frameIndex = 0;
    while (m_Running)
    {
        RenderDoc::OnFrame(++frameIndex);
        // Input first: a frame updates on the input that arrived before it,
        // then simulates, then renders. Polling after End() made every frame
        // act on the previous frame's input.
        m_Window->OnUpdate();
        if (!m_Running)
            break; // the poll delivered a close

        UHE::Profiler::BeginFrame();
        {
            UHE_PROFILE_SCOPE("Frame");
            {
                UHE_PROFILE_SCOPE("application");

                // Sampled as double: a float clock loses millisecond precision
                // after a few hours of uptime.
                const double time = glfwGetTime();
                Timestep timestep = static_cast<float>(time - m_LastFrameTime);
                m_LastFrameTime = time;
                // A fixed step makes frame N the same scene on every machine.
                if (m_Capture.FixedTimestep)
                    timestep = *m_Capture.FixedTimestep;

                if (timestep > 0.25f)
                    timestep = 0.25f;

                if (!m_Minimized)
                {
                    Audio::AudioEngine::Update();

                    // Shader hot reload, before anything records GPU work: a reload
                    // destroys and rebuilds pipelines, so it cannot happen mid-frame.
                    // A no-op unless the app enabled it (the editor does).
                    ShaderCache::Get().Tick();

                    Renderer::GetDevice().Begin();
                    // §9.1.4 resize policy: Begin may recreate the swapchain and skip
                    // the frame — layers must not record GPU work this iteration.
                    const bool frameSkipped = Renderer::GetDevice().FrameSkipped();

                    if (!frameSkipped)
                    {
                        if (m_SelfTestFrames)
                            m_SelfTestFrames->Declare();
                        for (Layer* layer : m_LayerStack)
                            layer->OnUpdate(timestep);
                        ++m_RenderedFrames;
                        RequestCaptureIfDue();
                    }

                    m_ImGuiLayer->Begin();
                    for (Layer* layer : m_LayerStack)
                        layer->OnImGuiRender();
                    m_ImGuiLayer->End();

                    Renderer::GetDevice().End();
                }
            }
            UHE_PROFILE_FRAMEMARK;
        }
        UHE::Profiler::EndFrame();

        if (m_SelfTestFrames && m_SelfTestFrames->Done())
        {
            m_SelfTestFrames->Finish(m_SelfTestResult);
            m_SelfTestFrames.reset();
            UHE_CORE_INFO("[RHI-SELFTEST] {0} checks, {1} failures (with frames)", m_SelfTestResult.Checks,
                          m_SelfTestResult.Failures);
            if (m_SelfTestExit)
            {
                m_ExitCode = m_SelfTestResult.Failures == 0 ? 0 : 1;
                Close();
            }
        }
    }
};
void Application::RequestCaptureIfDue()
{
    if (m_Capture.CaptureFrame != m_RenderedFrames) // also true when no capture is set
        return;
    const bool queued = Renderer::GetDevice().RequestFrameCapture([this](const RHI::RHIDevice::CapturedFrame& frame)
                                                                  { OnFrameCaptured(frame); });
    if (!queued)
    {
        UHE_CORE_ERROR("[CAPTURE] the device cannot capture frames");
        m_ExitCode = 1;
        Close();
    }
}

void Application::OnFrameCaptured(const RHI::RHIDevice::CapturedFrame& frame)
{
    const int stride = static_cast<int>(frame.Width) * 4;
    const int ok = stbi_write_png(m_Capture.CapturePath.c_str(), static_cast<int>(frame.Width),
                                  static_cast<int>(frame.Height), 4, frame.Rgba.data(), stride);
    if (ok)
    {
        UHE_CORE_INFO("[CAPTURE] wrote {0} ({1}x{2})", m_Capture.CapturePath, frame.Width, frame.Height);
        // The GPU cost of each pass, with the frame it describes (a few frames
        // old): a capture run doubles as a per-pass performance record.
        const auto& timings = Renderer::GetDevice().GetGpuPassTimings();
        float total = 0.0f;
        for (const RHI::GpuPassTiming& timing : timings)
        {
            total += timing.Milliseconds;
            UHE_CORE_INFO("[CAPTURE] GPU {0}: {1:.3f} ms", timing.Name, timing.Milliseconds);
        }
        if (!timings.empty())
            UHE_CORE_INFO("[CAPTURE] GPU total: {0:.3f} ms over {1} passes", total, timings.size());
    }
    else
    {
        UHE_CORE_ERROR("[CAPTURE] could not write {0}", m_Capture.CapturePath);
        m_ExitCode = 1;
    }
    Close();
}

bool Application::OnWindowClose(WindowCloseEvent& e)
{
    m_Running = false;
    return true;
}

bool Application::OnWindowResize(WindowResizeEvent& e)
{
    if (e.GetWidth() == 0 || e.GetHeight() == 0)
    {
        m_Minimized = true;
        return false;
    }
    m_Minimized = false;
    Renderer::OnWindowResize(e.GetWidth(), e.GetHeight());
    return false;
}
} // namespace UHE
