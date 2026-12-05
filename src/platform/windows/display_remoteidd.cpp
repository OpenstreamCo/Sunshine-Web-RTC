/**
 * @file src/platform/windows/display_remoteidd.cpp
 * @brief Definitions for the OpenStreamMS RemoteIdd capture backend.
 * @note snapshot() lives in display_vram.cpp, next to the other VRAM backends that share
 *       its image helpers.
 */
// standard includes
#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

// local includes
#include <d3dcompiler.h>

#include "display.h"
#include "misc.h"
#include "remoteidd/FrameConsumer.h"
#include "src/config.h"
#include "src/logging.h"

namespace platf::dxgi {
  using namespace std::literals;

  namespace {
    /**
     * @brief Read a process environment variable (Win32 view, not the CRT copy).
     */
    std::wstring env(const wchar_t *name) {
      wchar_t buf[64];
      DWORD n = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
      return (n > 0 && n < std::size(buf)) ? std::wstring(buf, n) : std::wstring();
    }

    /**
     * @brief Namespace prefix of the RemoteIdd named objects.
     *
     * The driver publishes in Global\. OSMS_RIDD_NS lets tests use Local\ without privileges.
     */
    std::wstring ridd_namespace() {
      if (auto ns = env(L"OSMS_RIDD_NS"); !ns.empty()) {
        return ns;
      }
      return REMOTEIDD_NS;
    }

    /**
     * @brief Terminal Services session whose slot this process reads.
     *
     * Sunshine runs inside the seat session; OSMS_RIDD_SESSION overrides it for tests.
     */
    uint32_t ridd_session() {
      if (auto s = env(L"OSMS_RIDD_SESSION"); !s.empty()) {
        return static_cast<uint32_t>(std::wcstoul(s.c_str(), nullptr, 10));
      }
      DWORD session = 0;
      ProcessIdToSessionId(GetCurrentProcessId(), &session);
      return session;
    }

    /**
     * @brief osms-mosaic.txt, written by OpenStreamMS next to this instance's sunshine.conf.
     *
     * See parse_mosaic_layout() for the format.
     */
    std::filesystem::path mosaic_path() {
      return std::filesystem::path(config::sunshine.config_file).parent_path() / "osms-mosaic.txt";
    }

    /**
     * @brief Whole content of osms-mosaic.txt, or empty when there is none.
     */
    std::string read_layout() {
      std::ifstream file(mosaic_path(), std::ios::binary);
      if (!file) {
        return {};
      }
      std::ostringstream content;
      content << file.rdbuf();
      return content.str();
    }

  }  // namespace

  int mosaic_area_cells(std::string_view area) {
    constexpr std::pair<std::string_view, int> areas[] {
      {"Full"sv, 0b1111},
      {"Left"sv, 0b0101},
      {"Right"sv, 0b1010},
      {"Top"sv, 0b0011},
      {"Bottom"sv, 0b1100},
      {"TopLeft"sv, 0b0001},
      {"TopRight"sv, 0b0010},
      {"BottomLeft"sv, 0b0100},
      {"BottomRight"sv, 0b1000},
    };
    for (const auto &[name, cells] : areas) {
      if (name == area) {
        return cells;
      }
    }
    return 0;
  }

  mosaic_layout_t parse_mosaic_layout(const std::string &text) {
    mosaic_layout_t layout;
    int used = 0;
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      if (line.empty() || line[0] == '#') {
        continue;
      }
      std::istringstream fields(line);
      std::string first;
      std::string second;
      if (!(fields >> first >> second)) {
        continue;
      }
      if (first == "canvas") {
        int w = 0;
        int h = 0;
        std::istringstream size(second);
        if ((size >> w) && (fields >> h) && w > 0 && h > 0) {
          layout.canvas_width = w;
          layout.canvas_height = h;
        }
        continue;
      }
      // Rest of the line: the waiting image path (it may contain spaces).
      std::string waiting;
      std::getline(fields, waiting);
      waiting.erase(0, waiting.find_first_not_of(" \t"));
      uint32_t session = 0;
      auto [end, ec] = std::from_chars(first.data(), first.data() + first.size(), session);
      int cells = mosaic_area_cells(second);
      if (ec != std::errc {} || end != first.data() + first.size() || !cells || (cells & used)) {
        BOOST_LOG(warning) << "RemoteIdd mosaic: skipping line \""sv << line << '"';
        continue;
      }
      used |= cells;
      layout.entries.push_back({session, cells, std::move(waiting)});
    }
    return layout;
  }

  std::optional<waiting_image_t> parse_waiting_image(const std::string &bytes) {
    if (bytes.size() < 12 || bytes.compare(0, 4, "OSWP") != 0) {
      return std::nullopt;
    }
    auto read_int = [&](size_t at) {
      return static_cast<int32_t>(static_cast<uint8_t>(bytes[at]) | (static_cast<uint8_t>(bytes[at + 1]) << 8) | (static_cast<uint8_t>(bytes[at + 2]) << 16) | (static_cast<uint32_t>(static_cast<uint8_t>(bytes[at + 3])) << 24));
    };
    waiting_image_t image;
    image.width = read_int(4);
    image.height = read_int(8);
    if (image.width <= 0 || image.height <= 0 || image.width > 16384 || image.height > 16384 || bytes.size() != 12 + static_cast<size_t>(image.width) * image.height * 4) {
      return std::nullopt;
    }
    image.bgra.assign(bytes.begin() + 12, bytes.end());
    return image;
  }

  mosaic_rect_t mosaic_rect(int cells, int canvas_width, int canvas_height) {
    const bool left = cells & 0b0101;
    const bool right = cells & 0b1010;
    const bool top = cells & 0b0011;
    const bool bottom = cells & 0b1100;
    const int w1 = canvas_width / 2;
    const int h1 = canvas_height / 2;
    return {
      left ? 0 : w1,
      top ? 0 : h1,
      left && right ? canvas_width : left ? w1 :
                                            canvas_width - w1,
      top && bottom ? canvas_height : top ? h1 :
                                            canvas_height - h1,
    };
  }

  namespace {
    /**
     * SDR white level of a seat in HDR: OpenStreamMS' RemoteIdd sets it to 200 nits
     * (kHdrSdrWhiteNits in Driver.cpp). DWM composes SDR content at that level, so scRGB
     * 200/80 = 2.5 is the white of the desktop and of SDR apps.
     */
    constexpr float seat_sdr_white_nits = 200.0f;

    /**
     * Puts an FP16 scRGB frame on the 8-bit sRGB canvas: back to the SDR range (80 nits over
     * the SDR white level), clipped to [0, 1] (HDR highlights and colours outside Rec. 709)
     * and sRGB-encoded, as an SDR seat's swapchain stores it. Compiled here rather than
     * shipped as a shader file: a missing file would stop every capture at startup.
     */
    constexpr std::string_view hdr_to_sdr_hlsl = R"(
struct vertex_t {
  float4 pos : SV_Position;
  float2 uv : TEXCOORD0;
};

vertex_t main_vs(uint id : SV_VertexID) {
  // One triangle that covers the viewport: uv (0,0) top left, (1,1) bottom right.
  vertex_t v;
  float2 uv = float2((id << 1) & 2, id & 2);
  v.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
  v.uv = uv;
  return v;
}

Texture2D frame_texture : register(t0);
SamplerState point_sampler : register(s0);
cbuffer scale_cbuffer : register(b0) {
  float sdr_scale;
};

float3 srgb_encode(float3 c) {
  return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055;
}

float4 main_ps(vertex_t input) : SV_Target {
  float3 rgb = saturate(frame_texture.Sample(point_sampler, input.uv).rgb * sdr_scale);
  return float4(srgb_encode(rgb), 1);
}
)";

    blob_t compile_hdr_to_sdr(const char *entry, const char *target) {
      ID3DBlob *code = nullptr;
      ID3DBlob *errors = nullptr;
      auto status = D3DCompile(hdr_to_sdr_hlsl.data(), hdr_to_sdr_hlsl.size(), "mosaic_hdr_to_sdr", nullptr, nullptr, entry, target, D3DCOMPILE_ENABLE_STRICTNESS, 0, &code, &errors);
      blob_t error_blob {errors};
      if (FAILED(status)) {
        BOOST_LOG(error) << "RemoteIdd mosaic: HDR conversion shader ["sv << entry << "] did not compile: "sv
                         << (errors ? std::string_view(static_cast<const char *>(errors->GetBufferPointer()), errors->GetBufferSize()) : "no message"sv);
        return blob_t {};
      }
      return blob_t {code};
    }
  }  // namespace

  bool ridd_capture_format_supported(DXGI_FORMAT format) {
    switch (format) {
      case DXGI_FORMAT_R16G16B16A16_FLOAT:
      case DXGI_FORMAT_B8G8R8A8_UNORM:
      case DXGI_FORMAT_B8G8R8X8_UNORM:
      case DXGI_FORMAT_R8G8B8A8_UNORM:
        return true;
      default:
        return false;
    }
  }

  // Out of line: FrameConsumer is incomplete in display.h.
  display_ridd_vram_t::display_ridd_vram_t() = default;
  display_ridd_vram_t::~display_ridd_vram_t() = default;

  int display_ridd_vram_t::init(const ::video::config_t &config, const std::string &display_name) {
    if (display_base_t::init(config, display_name)) {
      return -1;
    }

    // An SDR seat's swapchain is 8-bit BGRA; the mosaic canvas always is.
    capture_format = DXGI_FORMAT_B8G8R8A8_UNORM;

    auto ns = ridd_namespace();
    auto session = ridd_session();

    layout = read_layout();
    next_layout_check = std::chrono::steady_clock::now() + 250ms;
    auto parsed = parse_mosaic_layout(layout);
    bool listed = std::ranges::any_of(parsed.entries, [&](const mosaic_entry_t &e) {
      return e.session == session;
    });

    if (parsed.entries.size() < 2 || !listed) {
      consumer = std::make_unique<osms::ridd::FrameConsumer>(Microsoft::WRL::ComPtr<ID3D11Device>(device.get()), session, ns.c_str());
      if (!consumer->Open()) {
        BOOST_LOG(error) << "RemoteIdd: no frame slot for session "sv << session << "; is the driver running?"sv;
        return -1;
      }
      // A seat in HDR publishes FP16 scRGB: capture in the format of its frames (snapshot()
      // reinitializes when the seat switches).
      RemoteIddFrameInfo latest {};
      if (consumer->LatestFrame(&latest) && ridd_capture_format_supported(static_cast<DXGI_FORMAT>(latest.DxgiFormat))) {
        capture_format = static_cast<DXGI_FORMAT>(latest.DxgiFormat);
      }
      BOOST_LOG(info) << "RemoteIdd: reading frames for session "sv << session << " ["sv << dxgi_format_to_string(capture_format) << (is_hdr() ? ", HDR display]"sv : "]"sv);
      read_refresh_rate();
      return 0;
    }

    // Mosaic: OpenStreamMS sets the canvas size (the host session's own resolution) and
    // reconnects each session to the size of its part; the encoder scales the canvas to
    // the client like any display. Without a canvas line, the stream size is used.
    const int canvas_w = parsed.canvas_width ? parsed.canvas_width : config.width;
    const int canvas_h = parsed.canvas_height ? parsed.canvas_height : config.height;
    if (canvas_w <= 0 || canvas_h <= 0) {
      BOOST_LOG(error) << "RemoteIdd mosaic: invalid canvas size "sv << canvas_w << 'x' << canvas_h;
      return -1;
    }

    for (const auto &e : parsed.entries) {
      auto rect = mosaic_rect(e.cells, canvas_w, canvas_h);
      mosaic_tile_t tile;
      tile.session = e.session;
      tile.x = rect.x;
      tile.y = rect.y;
      tile.width = rect.width;
      tile.height = rect.height;
      if (!e.waiting.empty()) {
        load_waiting(tile, e.waiting);
      }

      if (e.session == session) {
        // Absolute mouse: the client points at the canvas, the desktop is this tile.
        offset_x -= tile.x;
        offset_y -= tile.y;
      }
      BOOST_LOG(info) << "RemoteIdd mosaic: session "sv << tile.session << " at "sv << tile.x << ',' << tile.y << ' ' << tile.width << 'x' << tile.height;
      tiles.push_back(std::move(tile));
    }

    width = width_before_rotation = canvas_w;
    height = height_before_rotation = canvas_h;

    D3D11_TEXTURE2D_DESC desc {};
    desc.Width = canvas_w;
    desc.Height = canvas_h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = capture_format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *raw_canvas = nullptr;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &raw_canvas))) {
      BOOST_LOG(error) << "RemoteIdd mosaic: failed to create the canvas"sv;
      return -1;
    }
    canvas.reset(raw_canvas);
    ID3D11RenderTargetView *raw_rt = nullptr;
    if (FAILED(device->CreateRenderTargetView(canvas.get(), nullptr, &raw_rt))) {
      BOOST_LOG(error) << "RemoteIdd mosaic: failed to create the canvas render target"sv;
      return -1;
    }
    canvas_rt.reset(raw_rt);
    clear_canvas();
    hdr_ready = init_hdr_conversion();

    for (auto &tile : tiles) {
      if (tile.session) {
        open_tile(tile);
      }
    }
    BOOST_LOG(info) << "RemoteIdd mosaic: "sv << tiles.size() << " sessions on a "sv << canvas_w << 'x' << canvas_h << " canvas"sv;
    return 0;
  }

  bool display_ridd_vram_t::is_hdr() {
    // The mosaic canvas is 8-bit sRGB whatever the host seat's display is.
    return tiles.empty() && display_vram_t::is_hdr();
  }

  bool display_ridd_vram_t::init_hdr_conversion() {
    auto vs_code = compile_hdr_to_sdr("main_vs", "vs_5_0");
    auto ps_code = compile_hdr_to_sdr("main_ps", "ps_5_0");
    if (!vs_code || !ps_code) {
      return false;
    }
    ID3D11VertexShader *vs = nullptr;
    ID3D11PixelShader *ps = nullptr;
    if (FAILED(device->CreateVertexShader(vs_code->GetBufferPointer(), vs_code->GetBufferSize(), nullptr, &vs))) {
      BOOST_LOG(error) << "RemoteIdd mosaic: failed to create the HDR conversion vertex shader"sv;
      return false;
    }
    hdr_vs.reset(vs);
    if (FAILED(device->CreatePixelShader(ps_code->GetBufferPointer(), ps_code->GetBufferSize(), nullptr, &ps))) {
      BOOST_LOG(error) << "RemoteIdd mosaic: failed to create the HDR conversion pixel shader"sv;
      return false;
    }
    hdr_ps.reset(ps);

    const float scale[4] {80.0f / seat_sdr_white_nits, 0.0f, 0.0f, 0.0f};  // a constant buffer is 16 bytes
    D3D11_BUFFER_DESC buffer {};
    buffer.ByteWidth = sizeof(scale);
    buffer.Usage = D3D11_USAGE_IMMUTABLE;
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA buffer_data {scale, 0, 0};
    ID3D11Buffer *raw_buffer = nullptr;
    if (FAILED(device->CreateBuffer(&buffer, &buffer_data, &raw_buffer))) {
      BOOST_LOG(error) << "RemoteIdd mosaic: failed to create the HDR conversion constant buffer"sv;
      return false;
    }
    hdr_scale.reset(raw_buffer);

    D3D11_SAMPLER_DESC sampler {};
    sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState *raw_sampler = nullptr;
    if (FAILED(device->CreateSamplerState(&sampler, &raw_sampler))) {
      BOOST_LOG(error) << "RemoteIdd mosaic: failed to create the HDR conversion sampler"sv;
      return false;
    }
    hdr_sampler.reset(raw_sampler);
    return true;
  }

  bool display_ridd_vram_t::draw_hdr_frame(mosaic_tile_t &tile, ID3D11Texture2D *src, UINT width, UINT height) {
    // The driver's texture is shared and held only briefly: copy the visible part (same
    // format) and convert the copy.
    if (!tile.hdr_copy || tile.hdr_width != width || tile.hdr_height != height) {
      tile.hdr_view.reset();
      tile.hdr_copy.reset();
      D3D11_TEXTURE2D_DESC desc {};
      desc.Width = width;
      desc.Height = height;
      desc.MipLevels = 1;
      desc.ArraySize = 1;
      desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
      desc.SampleDesc.Count = 1;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      ID3D11Texture2D *raw = nullptr;
      if (FAILED(device->CreateTexture2D(&desc, nullptr, &raw))) {
        return false;
      }
      tile.hdr_copy.reset(raw);
      ID3D11ShaderResourceView *view = nullptr;
      if (FAILED(device->CreateShaderResourceView(raw, nullptr, &view))) {
        tile.hdr_copy.reset();
        return false;
      }
      tile.hdr_view.reset(view);
      tile.hdr_width = width;
      tile.hdr_height = height;
    }

    D3D11_BOX box {0, 0, 0, width, height, 1};
    device_ctx->CopySubresourceRegion(tile.hdr_copy.get(), 0, 0, 0, 0, src, 0, &box);

    device_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    device_ctx->IASetInputLayout(nullptr);
    device_ctx->VSSetShader(hdr_vs.get(), nullptr, 0);
    device_ctx->PSSetShader(hdr_ps.get(), nullptr, 0);
    ID3D11Buffer *scale = hdr_scale.get();
    device_ctx->PSSetConstantBuffers(0, 1, &scale);
    ID3D11SamplerState *sampler = hdr_sampler.get();
    device_ctx->PSSetSamplers(0, 1, &sampler);
    ID3D11ShaderResourceView *view = tile.hdr_view.get();
    device_ctx->PSSetShaderResources(0, 1, &view);
    ID3D11RenderTargetView *target = canvas_rt.get();
    device_ctx->OMSetRenderTargets(1, &target, nullptr);
    device_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    device_ctx->RSSetState(nullptr);
    D3D11_VIEWPORT viewport {static_cast<float>(tile.x), static_cast<float>(tile.y), static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
    device_ctx->RSSetViewports(1, &viewport);
    device_ctx->Draw(3, 0);

    // Unbind, so the copy can be written again and the canvas copied out.
    ID3D11ShaderResourceView *no_view = nullptr;
    device_ctx->PSSetShaderResources(0, 1, &no_view);
    device_ctx->OMSetRenderTargets(0, nullptr, nullptr);
    return true;
  }

  void display_ridd_vram_t::read_refresh_rate() {
    DXGI_OUTPUT_DESC desc {};
    DEVMODEW mode {};
    mode.dmSize = sizeof(mode);
    // 0 and 1 mean "the hardware default": the rate stays unknown and capture() keeps its grid.
    if (!output || FAILED(output->GetDesc(&desc)) || !EnumDisplaySettingsW(desc.DeviceName, ENUM_CURRENT_SETTINGS, &mode) || mode.dmDisplayFrequency <= 1) {
      BOOST_LOG(info) << "RemoteIdd: display refresh rate unknown"sv;
      return;
    }
    display_refresh_rate = {static_cast<UINT>(mode.dmDisplayFrequency), 1};
    display_refresh_rate_rounded = static_cast<int>(mode.dmDisplayFrequency);
    // The driver stamps each frame with the QPC time IddCx presented it at.
    timestamps_on_display_ticks = true;
    BOOST_LOG(info) << "RemoteIdd: display refresh rate ["sv << mode.dmDisplayFrequency << "Hz]"sv;
  }

  bool display_ridd_vram_t::layout_changed() {
    auto now = std::chrono::steady_clock::now();
    if (now < next_layout_check) {
      return false;
    }
    next_layout_check = now + 250ms;
    if (read_layout() == layout) {
      return false;
    }
    BOOST_LOG(info) << "RemoteIdd: mosaic layout changed, reinitializing capture"sv;
    return true;
  }

  bool display_ridd_vram_t::open_tile(mosaic_tile_t &tile) {
    auto ns = ridd_namespace();
    auto reader = std::make_unique<osms::ridd::FrameConsumer>(Microsoft::WRL::ComPtr<ID3D11Device>(device.get()), tile.session, ns.c_str());
    if (!reader->Open()) {
      // The session may still be connecting: try again shortly.
      tile.next_open = std::chrono::steady_clock::now() + 500ms;
      return false;
    }
    tile.consumer = std::move(reader);
    tile.last_frame = 0;
    compose_now = true;
    BOOST_LOG(info) << "RemoteIdd mosaic: reading frames for session "sv << tile.session;
    return true;
  }

  void display_ridd_vram_t::clear_canvas() {
    constexpr float black[4] {0.0f, 0.0f, 0.0f, 1.0f};
    device_ctx->ClearRenderTargetView(canvas_rt.get(), black);
    for (auto &tile : tiles) {
      tile.last_frame = 0;
      tile.showing_waiting = false;
    }
    compose_now = true;
  }

  void display_ridd_vram_t::load_waiting(mosaic_tile_t &tile, const std::string &path) {
    std::ifstream file(std::filesystem::path(reinterpret_cast<const char8_t *>(path.c_str())), std::ios::binary);
    std::ostringstream content;
    if (file) {
      content << file.rdbuf();
    }
    auto image = parse_waiting_image(content.str());
    if (!image) {
      BOOST_LOG(warning) << "RemoteIdd mosaic: no valid waiting image at "sv << path;
      return;
    }
    D3D11_TEXTURE2D_DESC desc {};
    desc.Width = image->width;
    desc.Height = image->height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data {image->bgra.data(), static_cast<UINT>(image->width * 4), 0};
    ID3D11Texture2D *raw = nullptr;
    if (FAILED(device->CreateTexture2D(&desc, &data, &raw))) {
      BOOST_LOG(warning) << "RemoteIdd mosaic: failed to create the waiting image texture"sv;
      return;
    }
    tile.waiting.reset(raw);
  }

  void display_ridd_vram_t::draw_waiting(mosaic_tile_t &tile) {
    D3D11_TEXTURE2D_DESC desc;
    tile.waiting->GetDesc(&desc);
    // Same size as the part (OpenStreamMS draws it so); otherwise centred and cropped.
    const auto w = std::min<UINT>(desc.Width, tile.width);
    const auto h = std::min<UINT>(desc.Height, tile.height);
    const auto sx = (desc.Width - w) / 2;
    const auto sy = (desc.Height - h) / 2;
    D3D11_BOX box {sx, sy, 0, sx + w, sy + h, 1};
    device_ctx->CopySubresourceRegion(canvas.get(), 0, tile.x + (tile.width - static_cast<int>(w)) / 2, tile.y + (tile.height - static_cast<int>(h)) / 2, 0, tile.waiting.get(), 0, &box);
    tile.showing_waiting = true;
  }
}  // namespace platf::dxgi
