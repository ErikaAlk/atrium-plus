#include <d3d11.h>
#include <winrt/base.h>

#include "compare_cs.h"

#include <array>
#include <iostream>
#include <string_view>

namespace {

using winrt::check_hresult;
using winrt::com_ptr;

// 两条边都跨越不完整的线程组，且输入包含完全透明与不透明的像素。
constexpr UINT kWidth = 35, kHeight = 19;
using Pixels = std::array<UINT, kWidth * kHeight>;

bool CheckComparison(D3D_DRIVER_TYPE driver)
{
    com_ptr<ID3D11Device> device;
    com_ptr<ID3D11DeviceContext> context;
    check_hresult(D3D11CreateDevice(nullptr, driver, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, device.put(),
                                   nullptr, context.put()));
    com_ptr<ID3D11ComputeShader> shader;
    check_hresult(device->CreateComputeShader(g_CompareCS, sizeof(g_CompareCS), nullptr, shader.put()));
    context->CSSetShader(shader.get(), nullptr, 0);

    Pixels original{};
    for (UINT i = 0; i < original.size(); ++i)
        original[i] = 0x004080c0u | (i % 2 ? 0xff000000u : 0u);
    auto image = [&] {
        D3D11_TEXTURE2D_DESC desc{kWidth, kHeight, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE};
        D3D11_SUBRESOURCE_DATA data{original.data(), kWidth * sizeof(UINT)};
        com_ptr<ID3D11Texture2D> texture;
        check_hresult(device->CreateTexture2D(&desc, &data, texture.put()));
        return texture;
    };
    const auto previous = image(), current = image();
    com_ptr<ID3D11ShaderResourceView> prevView, curView;
    check_hresult(device->CreateShaderResourceView(previous.get(), nullptr, prevView.put()));
    check_hresult(device->CreateShaderResourceView(current.get(), nullptr, curView.put()));

    const UINT dims[] = {kWidth, kHeight, 0, 0};
    D3D11_SUBRESOURCE_DATA data{dims};
    D3D11_BUFFER_DESC params{sizeof(dims), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
    com_ptr<ID3D11Buffer> constants, result, staging;
    check_hresult(device->CreateBuffer(&params, &data, constants.put()));
    ID3D11Buffer* cb = constants.get();
    context->CSSetConstantBuffers(0, 1, &cb);
    D3D11_BUFFER_DESC output{sizeof(UINT), D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(UINT)};
    D3D11_BUFFER_DESC cpu{sizeof(UINT), D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ};
    check_hresult(device->CreateBuffer(&output, nullptr, result.put()));
    check_hresult(device->CreateBuffer(&cpu, nullptr, staging.put()));
    D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
    view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    view.Buffer.NumElements = 1;
    com_ptr<ID3D11UnorderedAccessView> counter;
    check_hresult(device->CreateUnorderedAccessView(result.get(), &view, counter.put()));
    auto compare = [&](const Pixels& pixels) {
        const UINT zero[4] = {};
        context->UpdateSubresource(current.get(), 0, nullptr, pixels.data(), kWidth * sizeof(UINT), 0);
        context->ClearUnorderedAccessViewUint(counter.get(), zero);
        ID3D11ShaderResourceView* inputs[] = {curView.get(), prevView.get()};
        ID3D11UnorderedAccessView* out = counter.get();
        context->CSSetShaderResources(0, 2, inputs);
        context->CSSetUnorderedAccessViews(0, 1, &out, nullptr);
        context->Dispatch((kWidth + 15) / 16, (kHeight + 15) / 16, 1);
        ID3D11ShaderResourceView* empty[2]{};
        out = nullptr;
        context->CSSetShaderResources(0, 2, empty);
        context->CSSetUnorderedAccessViews(0, 1, &out, nullptr);
        context->CopyResource(staging.get(), result.get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        check_hresult(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
        const UINT value = *static_cast<const UINT*>(mapped.pData);
        context->Unmap(staging.get(), 0);
        return value;
    };
    if (compare(original) != 0)
        return false;
    auto pixels = original;
    for (auto& pixel : pixels)
        pixel ^= 0xff000000;
    if (compare(pixels) != 0)
        return false;
    for (UINT channel : {1u, 256u, 65536u}) {
        for (size_t i : {size_t(0), size_t(15), size_t(16), size_t(16 * kWidth + 16), pixels.size() - 1}) {
            pixels = original;
            pixels[i] += channel;
            if (compare(pixels) != 1)
                return false;
        }
    }
    pixels.fill(0);
    return compare(pixels) == 1 && compare(original) == 0;
}

} // namespace

int main(int argc, char** argv)
{
    const bool hardware = argc == 2 && std::string_view(argv[1]) == "--hardware";
    if (!CheckComparison(hardware ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP)) {
        std::cerr << "背景变化检测结果与输入不一致。\n";
        return 1;
    }
    return 0;
}
