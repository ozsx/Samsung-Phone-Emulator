#include "HostDisplay.hpp"

#ifdef DM2Q_HAS_SDL
#include "Clock.hpp"
#include "Mdss.hpp"
#include "Png.hpp"
#include "Scanout.hpp"
#include "Spmi.hpp"
#include "Touchscreen.hpp"
#include <SDL.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{
SDL_Window* window;
SDL_Renderer* renderer;
SDL_Texture* texture;
std::mutex frameMutex;
std::vector<Types::U8> frame;
unsigned width = 1080, height = 2340;
unsigned textureWidth, textureHeight;
Types::U64 lastCapture, lastCommit;
bool dirty;
std::atomic<bool> active{false}, quitting{false}, snapshotRequested{false};
std::string snapshotPath;
struct Input { int kind, x, y; bool down; };
std::vector<Input> inputs;
void Queue(Input input)
{
    std::lock_guard<std::mutex> lock(frameMutex);
    inputs.push_back(input);
}
void Contact(int x, int y, bool down)
{
    int windowWidth, windowHeight;
    SDL_GetWindowSize(window, &windowWidth, &windowHeight);
    std::lock_guard<std::mutex> lock(frameMutex);
    const float scale = std::min(float(windowWidth) / width, float(windowHeight) / height);
    const int left = (windowWidth - width * scale) / 2, top = (windowHeight - height * scale) / 2;
    if (down && (x < left || y < top || x >= left + width * scale || y >= top + height * scale)) return;
    inputs.push_back({0, std::clamp(int((x - left) / scale), 0, int(width) - 1),
                         std::clamp(int((y - top) / scale), 0, int(height) - 1), down});
}
void Present()
{
    std::lock_guard<std::mutex> lock(frameMutex);
    if (dirty && !frame.empty())
    {
        if (!texture || textureWidth != width || textureHeight != height)
        {
            if (texture) SDL_DestroyTexture(texture);
            texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING, width, height);
            textureWidth = width; textureHeight = height;
        }
        if (texture) SDL_UpdateTexture(texture, nullptr, frame.data(), width * 4);
        dirty = false;
    }
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);
    if (texture)
    {
        int rw, rh;
        SDL_GetRendererOutputSize(renderer, &rw, &rh);
        const float scale = std::min(float(rw) / width, float(rh) / height);
        SDL_Rect destination = {int((rw - width * scale) / 2), int((rh - height * scale) / 2), int(width * scale), int(height * scale)};
        SDL_RenderCopy(renderer, texture, nullptr, &destination);
    }
    SDL_RenderPresent(renderer);
}
}
bool HostDisplay::Available()
{
    return std::getenv("DISPLAY") || std::getenv("WAYLAND_DISPLAY") || std::getenv("SDL_VIDEODRIVER");
}
bool HostDisplay::Start()
{
    if (active.load()) return true;
    if (SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) return false;
    window = SDL_CreateWindow("Galaxy S23 emulator", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 432, 936,
                              SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (window) renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
    if (window && !renderer) renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    if (!window || !renderer)
    {
        std::fprintf(stderr, "dm2q-emu: SDL: %s\n", SDL_GetError());
        Stop(); return false;
    }
    quitting.store(false); active.store(true);
    return true;
}
bool HostDisplay::Active() { return active.load(); }
bool HostDisplay::Capture()
{
    if (!active.load()) return true;
    if (quitting.load()) return false;
    std::lock_guard<std::mutex> lock(frameMutex);
    for (const auto& input : inputs)
    {
        switch (input.kind)
        {
            case 0: Touchscreen::Contact(input.x, input.y, input.down); break;
            case 1: Spmi::SetPowerKey(input.down); break;
            case 2: Spmi::SetVolumeUpKey(input.down); break;
            case 3: Spmi::SetVolumeDownKey(input.down); break;
        }
    }
    inputs.clear();
    const auto now = Clock::HostNanos();
    if (now - lastCapture >= 33333333ull && Mdss::CommitCount() != lastCommit)
    {
        lastCapture = now;
        Mdss::Composition composition = {};
        Mdss::DisplayComposition(composition);
        const auto bytes = Scanout::FrameBytes(composition);
        if (bytes)
        {
            frame.resize(bytes);
            Scanout::Report report = {};
            Types::U64 sequence = 0;
            auto status = Mdss::ReadComposed(composition, frame.data(), bytes, report, sequence);
            if (status == Types::Status::NotFound || status == Types::Status::InvalidArgument)
                status = Mdss::ReadDisplay(composition, frame.data(), bytes, report);
            if (Types::IsOk(status) || status == Types::Status::Unsupported || status == Types::Status::Unmapped)
            { width = composition.width; height = composition.height; lastCommit = composition.commitCount; dirty = true; }
        }
    }
    if (snapshotRequested.exchange(false) && !snapshotPath.empty() && frame.size() >= Types::U64(width) * height * 4)
        Png::WriteRgba(snapshotPath.c_str(), frame.data(), width, height);
    return true;
}
void HostDisplay::Stop()
{
    active.store(false);
    if (texture) SDL_DestroyTexture(texture);
    if (renderer) SDL_DestroyRenderer(renderer);
    if (window) SDL_DestroyWindow(window);
    texture = nullptr; renderer = nullptr; window = nullptr;
    textureWidth = textureHeight = 0;
    frame.clear(); inputs.clear(); lastCapture = lastCommit = 0;
    SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS);
}
void HostDisplay::SetSnapshotPath(const char* path)
{
    std::lock_guard<std::mutex> lock(frameMutex);
    snapshotPath = path ? path : "";
}
void HostDisplay::RequestSnapshot() { snapshotRequested.store(true); }
Machine::RunResult HostDisplay::Run(Types::U64 budget)
{
    if (!Active()) return Machine::RunSystem(budget);
    Machine::RunResult result = {};
    std::atomic<bool> done{false};
    std::thread worker([&] { result = Machine::RunSystem(budget); done.store(true); });
    while (!done.load())
    {
        SDL_Event event;
        while (SDL_PollEvent(&event))
        {
            if (event.type == SDL_QUIT) quitting.store(true);
            if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_FOCUS_LOST)
            { Queue({0,0,0,false}); Queue({1,0,0,false}); Queue({2,0,0,false}); Queue({3,0,0,false}); }
            if ((event.type == SDL_MOUSEBUTTONDOWN || event.type == SDL_MOUSEBUTTONUP) && event.button.button == SDL_BUTTON_LEFT)
                Contact(event.button.x, event.button.y, event.type == SDL_MOUSEBUTTONDOWN);
            if (event.type == SDL_MOUSEMOTION && (event.motion.state & SDL_BUTTON_LMASK)) Contact(event.motion.x, event.motion.y, true);
            if (event.type == SDL_KEYDOWN || event.type == SDL_KEYUP)
            {
                const bool down = event.type == SDL_KEYDOWN;
                if (event.key.repeat) continue;
                if (event.key.keysym.sym == SDLK_p) Queue({1,0,0,down});
                if (event.key.keysym.sym == SDLK_UP) Queue({2,0,0,down});
                if (event.key.keysym.sym == SDLK_DOWN) Queue({3,0,0,down});
            }
        }
        Present();
        SDL_Delay(10);
    }
    worker.join();
    return result;
}
#else
bool HostDisplay::Available() { return false; }
bool HostDisplay::Start() { return false; }
bool HostDisplay::Active() { return false; }
bool HostDisplay::Capture() { return true; }
void HostDisplay::Stop() {}
void HostDisplay::SetSnapshotPath(const char*) {}
void HostDisplay::RequestSnapshot() {}
Machine::RunResult HostDisplay::Run(Types::U64 budget) { return Machine::RunSystem(budget); }
#endif
