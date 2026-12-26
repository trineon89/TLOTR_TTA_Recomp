# What this port adds to the pinned BozoEngine release: FSR 1 for the 3D (upscaling at a render scale under 1, its
# sharpening at every scale). Applied by cmake/bozo_engine_fetch.cmake to the tree it has just unpacked, with CMake alone (a player's PC may
# have neither git nor patch). Each edit's old text must be there exactly once, so a pin bump that moves it stops here
# instead of building something else. Drop this file, and its lines in the fetch, once the engine has FSR itself.
# The port's own code asks BOZO_RENDER_FSR1 (renderer.h), so it still builds on an engine without these edits.
function(bozo_engine_edit file old new)
    file(READ "${bozo_engine_edit_tree}/${file}" text)
    string(FIND "${text}" "${old}" first)
    string(FIND "${text}" "${old}" last REVERSE)
    if(first EQUAL -1 OR NOT first EQUAL last)
        message(FATAL_ERROR "BozoEngine: ${file} is not the one cmake/bozo_engine_edits.cmake was written for "
                            "(its text is missing or there twice):\n${old}")
    endif()
    string(REPLACE "${old}" "${new}" text "${text}")
    file(WRITE "${bozo_engine_edit_tree}/${file}" "${text}")
endfunction()

function(bozo_engine_apply_edits bozo_engine_edit_tree)
    file(COPY "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/bozo_engine_fsr1.h" DESTINATION "${bozo_engine_edit_tree}/runtime/render")

    # The renderer's settings.
    set(renderer runtime/include/bozo/render/renderer.h)
    bozo_engine_edit(${renderer} [==[        // Texture assets (Texture::asset) drawn from scaled copies]==]
[==[        // The 3D drawn below the window's size (a render scale under 1) upscaled to it with FSR 1 (EASU, then RCAS)
        // instead of bilinear filtering; at a scale of 1 or more, RCAS alone over the picture at the window's size.
        // The sharpness in stops taken off RCAS's most: 0 the sharpest, each whole stop half as much. Live.
#define BOZO_RENDER_FSR1 1
        void setFsr(bool on) { m_fsr.store(on, std::memory_order_relaxed); }
        bool fsr() const { return m_fsr.load(std::memory_order_relaxed); }
        void setFsrSharpness(float stops) { m_fsrSharpness.store(std::clamp(stops, 0.0f, 4.0f), std::memory_order_relaxed); }
        float fsrSharpness() const { return m_fsrSharpness.load(std::memory_order_relaxed); }
        // Texture assets (Texture::asset) drawn from scaled copies]==])
    bozo_engine_edit(${renderer} [==[        std::atomic<float> m_renderScale{1.0f};
]==] [==[        std::atomic<float> m_renderScale{1.0f};
        std::atomic<bool> m_fsr{true};
        std::atomic<float> m_fsrSharpness{1.0f};
]==])

    # The two passes, before the frame goes to the window.
    set(present runtime/render/present_gl.cpp)
    bozo_engine_edit(${present} [==[#include "bozo/render/renderer.h"
]==] [==[#include "bozo/render/renderer.h"
#include "bozo_engine_fsr1.h"
]==])
    bozo_engine_edit(${present} [==[        // The gathered 2D, drawn with `textureId` under `blend` onto the current framebuffer (viewport w x h).
]==] [==[        // FSR 1: the frame's target at width x height, sharpened. A smaller target is upscaled by EASU into the first
        // texture, a larger one averaged down into it (flatBox and flatFoot as the present set them), one of that size
        // is taken as it is; then RCAS into the second. Returns the second, or 0 when the GPU refuses (then not tried again). presentTo is left bound, with
        // the viewport given.
        gl::GLuint fsrShaders[2] = {0, 0}, fsrVao = 0, fsrFbo = 0, fsrImages[2] = {0, 0};
        gl::GLint locFsrInput = -1, locFsrOutput = -1, locFsrSharpness = -1;
        int fsrWidth = 0, fsrHeight = 0;
        bool fsrRefused = false;
        gl::GLuint fsr(int width, int height, float stops, const gl::GLint *viewport)
        {
            const gl::Api &g = gl::api();
            if (fsrRefused)
                return 0;
            if (fsrFbo == 0)
            {
                fsrShaders[0] = linkProgram(kFsrVertexShader, kFsrEasuShader);
                fsrShaders[1] = linkProgram(kFsrVertexShader, kFsrRcasShader);
                fsrRefused = fsrShaders[0] == 0 || fsrShaders[1] == 0;
                if (fsrRefused)
                    return 0;
                locFsrInput = g.GetUniformLocation(fsrShaders[0], "uInput");
                locFsrOutput = g.GetUniformLocation(fsrShaders[0], "uOutput");
                locFsrSharpness = g.GetUniformLocation(fsrShaders[1], "uSharpness");
                for (const gl::GLuint program : fsrShaders)
                {
                    g.UseProgram(program);
                    g.Uniform1i(g.GetUniformLocation(program, "uTex"), 0);
                }
                g.GenVertexArrays(1, &fsrVao);
                g.GenFramebuffers(1, &fsrFbo);
            }
            g.ActiveTexture(gl::kTexture0);
            const bool resized = fsrWidth != width || fsrHeight != height;
            if (resized)
            {
                for (gl::GLuint &image : fsrImages)
                {
                    if (image != 0)
                        g.DeleteTextures(1, &image);
                    image = makeTexture(nullptr, width, height, gl::kClampToEdge);
                }
                fsrWidth = width;
                fsrHeight = height;
            }
            g.BindFramebuffer(gl::kFramebuffer, fsrFbo);
            g.Viewport(0, 0, width, height);
            g.Disable(gl::kBlend);
            g.ColorMask(gl::kTrue, gl::kTrue, gl::kTrue, gl::kTrue);
            g.BindVertexArray(fsrVao);
            const bool same = targetWidth == width && targetHeight == height;
            for (int pass = 0; pass < 2 && !fsrRefused; ++pass)
            {
                g.FramebufferTexture2D(gl::kFramebuffer, gl::kColorAttachment0, gl::kTexture2D, fsrImages[pass], 0);
                if (resized && g.CheckFramebufferStatus(gl::kFramebuffer) != gl::kFramebufferComplete)
                {
                    std::fprintf(stderr, "[renderer] the %d x %d FSR target is incomplete: bilinear instead\n", width, height);
                    fsrRefused = true;
                    break;
                }
                if (pass == 0 && same)
                    continue;
                if (pass == 0 && flatBox > 0)
                {
                    rectangle(colour, FlatBlend::Replace, 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f,
                              1.0f, 0.0f, width, height);
                    g.Disable(gl::kBlend);
                    g.BindVertexArray(fsrVao);
                    continue;
                }
                g.UseProgram(fsrShaders[pass]);
                if (pass == 0)
                {
                    g.Uniform2f(locFsrInput, static_cast<float>(targetWidth), static_cast<float>(targetHeight));
                    g.Uniform2f(locFsrOutput, static_cast<float>(width), static_cast<float>(height));
                }
                else
                    g.Uniform1f(locFsrSharpness, std::exp2(-stops));
                g.BindTexture(gl::kTexture2D, pass == 0 || same ? colour : fsrImages[0]);
                g.DrawArrays(gl::kTriangles, 0, 3);
            }
            g.BindVertexArray(0);
            g.UseProgram(0);
            g.Enable(gl::kBlend);
            g.BindFramebuffer(gl::kFramebuffer, presentTo);
            g.Viewport(viewport[0], viewport[1], viewport[2], viewport[3]);
            return fsrRefused ? 0 : fsrImages[1];
        }

        // The gathered 2D, drawn with `textureId` under `blend` onto the current framebuffer (viewport w x h).
]==])
    bozo_engine_edit(${present} [==[            if (sourceCopy) g.DeleteTextures(1, &sourceCopy);
]==] [==[            for (gl::GLuint &image : fsrImages)
                if (image) { g.DeleteTextures(1, &image); image = 0; }
            for (gl::GLuint &program : fsrShaders)
                if (program) { g.DeleteProgram(program); program = 0; }
            if (fsrVao) g.DeleteVertexArrays(1, &fsrVao);
            if (fsrFbo) g.DeleteFramebuffers(1, &fsrFbo);
            fsrVao = fsrFbo = 0; fsrWidth = fsrHeight = 0; fsrRefused = false;
            if (sourceCopy) g.DeleteTextures(1, &sourceCopy);
]==])
    bozo_engine_edit(${present} [==[        gpu.rectangle(gpu.colour, under || !m_presentsAlone ? FlatBlend::Premultiplied : FlatBlend::Replace, x, y, width, height, 0.0f, 1.0f,
]==] [==[        gl::GLuint shown = 0;
        if (fsr() && width > 0.0f && height > 0.0f)
            shown = gpu.fsr(std::max(1, static_cast<int>(std::lround(width))), std::max(1, static_cast<int>(std::lround(height))),
                            fsrSharpness(), viewport);
        if (shown)
            gpu.flatBox = 0; // at the window's size already
        gpu.rectangle(shown ? shown : gpu.colour, under || !m_presentsAlone ? FlatBlend::Premultiplied : FlatBlend::Replace, x, y, width, height, 0.0f, 1.0f,
]==])

    # The video settings (video.ini, PS2X_UPSCALER, PS2X_FSR_SHARPNESS) and the settings window's Video tab.
    bozo_engine_edit(runtime/include/bozo/app/video_settings.h [==[        int gsScale = 1;          // the fork's GS]==]
[==[        // FSR 1 (Renderer::setFsr, live): a render scale under 1 upscaled with it rather than bilinear filtering, any
        // other sharpened; and its sharpness in stops taken off the most (0 the sharpest).
        bool fsr = true;
        float fsrSharpness = 1.0f;
        int gsScale = 1;          // the fork's GS]==])
    set(video runtime/app/video_settings.cpp)
    bozo_engine_edit(${video} [==[            settings.gsScale = std::clamp(settings.gsScale, 1, 4);
]==] [==[            settings.fsrSharpness = std::clamp(settings.fsrSharpness, 0.0f, 4.0f);
            settings.gsScale = std::clamp(settings.gsScale, 1, 4);
]==])
    bozo_engine_edit(${video} [==[                else if (name == "gs_scale")
]==] [==[                else if (name == "upscaler")
                    settings.fsr = value != "bilinear";
                else if (name == "fsr_sharpness")
                    settings.fsrSharpness = static_cast<float>(std::atof(value.c_str()));
                else if (name == "gs_scale")
]==])
    bozo_engine_edit(${video} [==[        if (const char *rate = std::getenv("PS2X_FRAME_RATE"); rate && *rate)
]==] [==[        if (const char *upscaler = std::getenv("PS2X_UPSCALER"); upscaler && *upscaler)
            settings.fsr = std::string_view(upscaler) != "bilinear";
        if (const char *sharpness = std::getenv("PS2X_FSR_SHARPNESS"); sharpness && *sharpness)
            settings.fsrSharpness = static_cast<float>(std::atof(sharpness));
        if (const char *rate = std::getenv("PS2X_FRAME_RATE"); rate && *rate)
]==])
    foreach(from target g_edited)
        bozo_engine_edit(${video} "        render::Renderer::instance().setRenderScale(${from}.renderScale);
" "        render::Renderer::instance().setRenderScale(${from}.renderScale);
        render::Renderer::instance().setFsr(${from}.fsr);
        render::Renderer::instance().setFsrSharpness(${from}.fsrSharpness);
")
    endforeach()
    bozo_engine_edit(${video} [==[                "\n[video]\n"
]==] [==[                "# upscaler: fsr1 (a render_scale under 1 upscaled with FSR 1, any other sharpened by it) or bilinear\n"
                "# (PS2X_UPSCALER). fsr_sharpness: 0 the sharpest, each whole step half as much (0 to 4; PS2X_FSR_SHARPNESS).\n"
                "\n[video]\n"
]==])
    bozo_engine_edit(${video} [==[             << "gs_scale = " << s.gsScale << "\n"
]==] [==[             << "upscaler = " << (s.fsr ? "fsr1" : "bilinear") << "\n"
             << "fsr_sharpness = " << s.fsrSharpness << "\n"
             << "gs_scale = " << s.gsScale << "\n"
]==])

    set(panel runtime/app/panel.cpp)
    bozo_engine_edit(${panel} [==[            static const float kScales[] = {0.5f, 0.75f, 1.0f, 1.5f, 2.0f};
            static const char *kNames[] = {"50%", "75%", "100%", "150%", "200%"};
            int index = 2;
]==] [==[            static const float kScales[] = {0.5f, 0.59f, 0.67f, 0.75f, 1.0f, 1.5f, 2.0f};
            static const char *kNames[] = {"50%", "59%", "67%", "75%", "100%", "150%", "200%"};
            int index = 4;
]==])
    bozo_engine_edit(${panel} [==[                edited.renderScale = kScales[index];
        }
]==] [==[                edited.renderScale = kScales[index];
        }
        {
            static const char *kNames[] = {"Bilinear", "FSR 1"};
            int index = edited.fsr ? 1 : 0;
            if (ui::choiceRow("Upscaling", withEnv("FSR 1 upscales a render scale under 100% and sharpens any other. Bilinear does neither.", "PS2X_UPSCALER").c_str(),
                              &index, kNames, IM_ARRAYSIZE(kNames)))
                edited.fsr = index == 1;
            static const float kStops[] = {2.0f, 1.0f, 0.2f, 0.0f};
            static const char *kSharpness[] = {"Low", "Medium", "High", "Highest"};
            int sharpness = 1;
            for (int i = 0; i < IM_ARRAYSIZE(kStops); ++i)
                if (std::fabs(edited.fsrSharpness - kStops[i]) < 0.01f)
                    sharpness = i;
            ImGui::BeginDisabled(!edited.fsr);
            if (ui::choiceRow("FSR sharpness", withEnv("", "PS2X_FSR_SHARPNESS").c_str(), &sharpness, kSharpness, IM_ARRAYSIZE(kSharpness)))
                edited.fsrSharpness = kStops[sharpness];
            ImGui::EndDisabled();
        }
]==])
endfunction()
