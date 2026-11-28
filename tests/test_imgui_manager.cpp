#include <doctest/doctest.h>
#include <imgui.h>

#include <memory>

#include "ImGuiManager.h"
#include "VulkanUtils.h"

// ImGuiManager's constructor creates the ImGui context and applies the theme,
// and nothing more: the GLFW and Vulkan backends are only brought up by
// finalizeInit(). Everything about the context's lifetime, the style/font
// callbacks and the theme can therefore be tested here with no window, no
// device and no display. (The backend half — pipeline swap on a format change,
// textures surviving a swap-chain rebuild — needs the real renderer and is
// covered by the swap-chain-recreation smoke test.)

namespace {

// The built-in theme's window background: ImColor(24, 24, 24, 255).
constexpr float kBuiltInWindowBg = 24.0F / 255.0F;

auto windowBgRed() -> float {
  return ImGui::GetStyle().Colors[ImGuiCol_WindowBg].x;
}

}  // namespace

TEST_CASE("ImGuiManager owns an ImGui context with the built-in theme") {
  REQUIRE(ImGui::GetCurrentContext() == nullptr);
  {
    const ImGuiManager manager{ImGuiBackendInfo{}};
    REQUIRE(ImGui::GetCurrentContext() != nullptr);

    CHECK(ImGui::GetStyle().WindowRounding == doctest::Approx(8.0F));
    CHECK(windowBgRed() == doctest::Approx(kBuiltInWindowBg));
    // Stateless UI: no imgui.ini is read or written.
    CHECK(ImGui::GetIO().IniFilename == nullptr);
  }
  // The only manager is gone, and so is its context.
  CHECK(ImGui::GetCurrentContext() == nullptr);
}

TEST_CASE("ImGuiManager runs a style callback exactly once") {
  ImGuiManager manager{ImGuiBackendInfo{}};
  const float defaultPadding = ImGui::GetStyle().WindowPadding.x;

  // Deliberately not idempotent — the usual shape of a HiDPI style callback.
  // Applied twice it would scale twice.
  int calls = 0;
  manager.setStyleCallback([&calls]() -> void {
    ++calls;
    ImGui::GetStyle().ScaleAllSizes(2.0F);
  });
  CHECK(calls == 1);
  CHECK(ImGui::GetStyle().WindowPadding.x ==
        doctest::Approx(defaultPadding * 2.0F));
  // It runs on top of the built-in theme rather than instead of it, so what
  // the callback did not touch is still the built-in look.
  CHECK(windowBgRed() == doctest::Approx(kBuiltInWindowBg));

  // Nothing later replays it — not even a render-pass swap. (The backends are
  // not initialised here, so this only updates the manager's stored state.)
  manager.setRenderPass(VK_NULL_HANDLE, /*linearizeStyleColors=*/false);
  CHECK(calls == 1);
  CHECK(ImGui::GetStyle().WindowPadding.x ==
        doctest::Approx(defaultPadding * 2.0F));
}

TEST_CASE("ImGuiManager restores the built-in theme for an empty callback") {
  ImGuiManager manager{ImGuiBackendInfo{}};

  manager.setStyleCallback([]() -> void { ImGui::StyleColorsLight(); });
  CHECK(windowBgRed() > 0.5F);  // light theme: a near-white background

  manager.setStyleCallback({});
  CHECK(windowBgRed() == doctest::Approx(kBuiltInWindowBg));
  CHECK(ImGui::GetStyle().WindowRounding == doctest::Approx(8.0F));
}

TEST_CASE("ImGuiManager runs a font callback exactly once") {
  ImGuiManager manager{ImGuiBackendInfo{}};

  int calls = 0;
  manager.setFontCallback([&calls]() -> void { ++calls; });
  CHECK(calls == 1);

  // Fonts live in the context's atlas for as long as the context does, and the
  // context is never rebuilt — so there is nothing that should replay it.
  manager.setRenderPass(VK_NULL_HANDLE, /*linearizeStyleColors=*/false);
  CHECK(calls == 1);

  // An empty function is accepted and does nothing.
  CHECK_NOTHROW(manager.setFontCallback({}));
}

TEST_CASE("ImGuiManager keeps the built-in palette in the surface encoding") {
  // On an sRGB swap-chain the GPU encodes on write, so the palette has to be
  // stored linear to come out as authored.
  ImGuiBackendInfo info;
  info.linearizeStyleColors = true;
  ImGuiManager manager(info);
  const float linearWindowBg = vkutil::srgbToLinear(kBuiltInWindowBg);
  CHECK(windowBgRed() == doctest::Approx(linearWindowBg));

  // A surface-format change that flips the encoding rebuilds the palette...
  manager.setRenderPass(VK_NULL_HANDLE, /*linearizeStyleColors=*/false);
  CHECK(windowBgRed() == doctest::Approx(kBuiltInWindowBg));
  // ...in both directions, and without compounding the conversion.
  manager.setRenderPass(VK_NULL_HANDLE, /*linearizeStyleColors=*/true);
  CHECK(windowBgRed() == doctest::Approx(linearWindowBg));
  manager.setRenderPass(VK_NULL_HANDLE, /*linearizeStyleColors=*/true);
  CHECK(windowBgRed() == doctest::Approx(linearWindowBg));

  // Once the app has styled ImGui itself, the colours are the app's to
  // convert: a format change must not overwrite them.
  manager.setStyleCallback([]() -> void {
    ImGui::GetStyle().Colors[ImGuiCol_WindowBg] = ImVec4(0.25F, 0.5F, 0.75F, 1);
  });
  manager.setRenderPass(VK_NULL_HANDLE, /*linearizeStyleColors=*/false);
  CHECK(windowBgRed() == doctest::Approx(0.25F));
}

TEST_CASE("each ImGuiManager owns its own ImGui context") {
  static int firstMarker = 0;
  static int secondMarker = 0;

  auto first = std::make_unique<ImGuiManager>(ImGuiBackendInfo{});
  ImGuiContext *firstContext = ImGui::GetCurrentContext();
  ImGui::GetIO().UserData = &firstMarker;

  {
    // ImGui::CreateContext() leaves an existing context current, so a manager
    // that relied on "the current context" would configure — and later
    // destroy — the first manager's context instead of its own.
    ImGuiManager second{ImGuiBackendInfo{}};
    CHECK(ImGui::GetCurrentContext() != firstContext);
    CHECK(ImGui::GetIO().UserData == nullptr);
    ImGui::GetIO().UserData = &secondMarker;

    // Using a manager makes its context the current one.
    first->setFontCallback([]() -> void {});
    CHECK(ImGui::GetCurrentContext() == firstContext);
    CHECK(ImGui::GetIO().UserData == &firstMarker);
    second.setFontCallback([]() -> void {});
    CHECK(ImGui::GetIO().UserData == &secondMarker);
  }

  // The second manager died while its context was current. The survivor's
  // context takes over instead of leaving ImGui with none.
  CHECK(ImGui::GetCurrentContext() == firstContext);
  CHECK(ImGui::GetIO().UserData == &firstMarker);

  first.reset();
  CHECK(ImGui::GetCurrentContext() == nullptr);
}

TEST_CASE("destroying an ImGuiManager leaves another current context alone") {
  // Not last-in-first-out: the older manager goes first, while the newer one's
  // context is current.
  auto first = std::make_unique<ImGuiManager>(ImGuiBackendInfo{});
  const ImGuiManager second{ImGuiBackendInfo{}};
  ImGuiContext *secondContext = ImGui::GetCurrentContext();

  first.reset();
  CHECK(ImGui::GetCurrentContext() == secondContext);
}
