// Records every frame the primary display shows as a 120x67 thumbnail, to find one-frame flashes (generated frames
// included). The image is reduced on the GPU, so the recording keeps up at 240 Hz and 4K.
//
//   flash_watch <out.bin> <seconds>
//
// Output: "FLSH", width, height, count (u32 each), then per frame: present time in seconds (f64), frames the display
// showed since the last record (u32, above 1 means some were missed), padding (u32), width*height BGRA pixels.
// analyze.py reads it.
#include <d3d11.h>
#include <dxgi1_6.h>
#include <windows.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT kMip = 5;

[[noreturn]] void Fail(const char* what, HRESULT hr) {
  std::fprintf(stderr, "%s failed: 0x%08lx\n", what, static_cast<unsigned long>(hr));
  std::exit(1);
}

void Check(HRESULT hr, const char* what) {
  if (FAILED(hr)) Fail(what, hr);
}

struct Pending {
  ComPtr<ID3D11Texture2D> staging;
  double time;
  uint32_t shown;
};

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::fprintf(stderr, "flash_watch <out.bin> <seconds>\n");
    return 1;
  }
  const double seconds = std::atof(argv[2]);
  if (seconds <= 0 || seconds > 120) {
    std::fprintf(stderr, "1 to 120 seconds\n");
    return 1;
  }
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  Check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr,
                          &context),
        "D3D11CreateDevice");
  ComPtr<IDXGIDevice> dxgi;
  Check(device.As(&dxgi), "IDXGIDevice");
  dxgi->SetGPUThreadPriority(7);  // a refusal only costs missed frames, which are counted
  ComPtr<IDXGIAdapter> adapter;
  Check(dxgi->GetAdapter(&adapter), "GetAdapter");
  ComPtr<IDXGIOutput> output;
  Check(adapter->EnumOutputs(0, &output), "EnumOutputs");
  ComPtr<IDXGIOutput1> output1;
  Check(output.As(&output1), "IDXGIOutput1");
  ComPtr<IDXGIOutputDuplication> duplication;
  Check(output1->DuplicateOutput(device.Get(), &duplication), "DuplicateOutput");

  LARGE_INTEGER frequency, now;
  QueryPerformanceFrequency(&frequency);
  QueryPerformanceCounter(&now);
  const double start = static_cast<double>(now.QuadPart) / frequency.QuadPart;
  std::printf("start %.6f\n", start);  // the clock of the add-on's "lightwatch"
  const auto elapsed = [&] {
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) / frequency.QuadPart - start;
  };

  ComPtr<ID3D11Texture2D> reduced;
  ComPtr<ID3D11ShaderResourceView> view;
  D3D11_TEXTURE2D_DESC small_desc = {};
  std::vector<ComPtr<ID3D11Texture2D>> free_list;
  std::deque<Pending> pending;
  std::vector<uint8_t> records;
  uint32_t count = 0;

  const auto drain = [&](size_t keep) {
    while (pending.size() > keep) {
      Pending& p = pending.front();
      D3D11_MAPPED_SUBRESOURCE map;
      Check(context->Map(p.staging.Get(), 0, D3D11_MAP_READ, 0, &map), "Map");
      const size_t row = small_desc.Width * 4, at = records.size();
      const uint32_t padding = 0;
      records.resize(at + 16 + row * small_desc.Height);
      std::memcpy(&records[at], &p.time, 8);
      std::memcpy(&records[at + 8], &p.shown, 4);
      std::memcpy(&records[at + 12], &padding, 4);
      for (UINT y = 0; y < small_desc.Height; ++y)
        std::memcpy(&records[at + 16 + y * row], static_cast<const uint8_t*>(map.pData) + y * map.RowPitch, row);
      context->Unmap(p.staging.Get(), 0);
      free_list.push_back(std::move(p.staging));
      pending.pop_front();
      ++count;
    }
  };

  while (elapsed() < seconds) {
    DXGI_OUTDUPL_FRAME_INFO info;
    ComPtr<IDXGIResource> resource;
    const HRESULT hr = duplication->AcquireNextFrame(50, &info, &resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
    if (hr == DXGI_ERROR_ACCESS_LOST) {
      std::fprintf(stderr, "The display mode changed at %.2f s; stopped there.\n", elapsed());
      break;
    }
    Check(hr, "AcquireNextFrame");
    if (info.LastPresentTime.QuadPart == 0) {  // only the mouse moved
      duplication->ReleaseFrame();
      continue;
    }
    ComPtr<ID3D11Texture2D> frame;
    Check(resource.As(&frame), "frame texture");
    if (!reduced) {
      D3D11_TEXTURE2D_DESC desc;
      frame->GetDesc(&desc);
      desc.MipLevels = kMip + 1;
      desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.CPUAccessFlags = 0;
      Check(device->CreateTexture2D(&desc, nullptr, &reduced), "CreateTexture2D");
      Check(device->CreateShaderResourceView(reduced.Get(), nullptr, &view), "CreateShaderResourceView");
      small_desc = desc;
      small_desc.Width = desc.Width >> kMip;
      small_desc.Height = desc.Height >> kMip;
      small_desc.MipLevels = 1;
      small_desc.BindFlags = 0;
      small_desc.MiscFlags = 0;
      small_desc.Usage = D3D11_USAGE_STAGING;
      small_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      records.reserve(static_cast<size_t>(seconds * 260) * (16 + small_desc.Width * small_desc.Height * 4));
    }
    context->CopySubresourceRegion(reduced.Get(), 0, 0, 0, 0, frame.Get(), 0, nullptr);
    duplication->ReleaseFrame();
    context->GenerateMips(view.Get());
    Pending p;
    if (free_list.empty()) {
      Check(device->CreateTexture2D(&small_desc, nullptr, &p.staging), "staging texture");
    } else {
      p.staging = std::move(free_list.back());
      free_list.pop_back();
    }
    context->CopySubresourceRegion(p.staging.Get(), 0, 0, 0, 0, reduced.Get(), kMip, nullptr);
    context->Flush();
    p.time = static_cast<double>(info.LastPresentTime.QuadPart) / frequency.QuadPart - start;
    p.shown = info.AccumulatedFrames;
    pending.push_back(std::move(p));
    drain(6);
  }
  drain(0);

  std::FILE* file = nullptr;
  if (fopen_s(&file, argv[1], "wb") != 0 || file == nullptr) {
    std::fprintf(stderr, "Could not write %s\n", argv[1]);
    return 1;
  }
  const uint32_t header[3] = {small_desc.Width, small_desc.Height, count};
  std::fwrite("FLSH", 1, 4, file);
  std::fwrite(header, 4, 3, file);
  std::fwrite(records.data(), 1, records.size(), file);
  std::fclose(file);
  std::printf("%u frames\n", count);
  return 0;
}
