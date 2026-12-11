// Windows H.264 decoder (Media Foundation): D3D11 DXVA when supported, software otherwise.
// Low-latency decoding (no B-frames); split NV12 into YUV 4:2:0 planes for CRI.

#include "movie/movie_native.h"

#if defined(_WIN32)
#include "movie/movie_annexb.h"

#include <rex/logging/log_category.h>

#include <windows.h>
#include <d3d10_1.h> // ID3D10Multithread; include before d3d11.h
#include <d3d11.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <atomic>
#include <cstring>
#include <format>

namespace sst::movie::native
{
  namespace
  {
    using Microsoft::WRL::ComPtr;

    // Initialize COM per decoder thread; release on thread exit
    struct ComThread
    {
      bool owned = false;
      ComThread() { owned = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
      ~ComThread()
      {
        if (owned)
          CoUninitialize();
      }
    };

    void EnterCom()
    {
      thread_local ComThread com;
      (void)com;
    }

    bool MfStarted()
    {
      static const bool started = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
      return started;
    }

    class MfDecoder final : public HwDecoder
    {
    public:
      ~MfDecoder() override
      {
        if (mft_)
        {
          mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
          mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
        }
      }

      bool Init(const std::vector<uint8_t> &sps, const std::vector<uint8_t> &pps, std::string &error)
      {
        sps_ = sps;
        pps_ = pps;
        EnterCom();

        if (!MfStarted())
          return error = "Media Foundation didn't start", false;

        // Use the synchronous H.264 decoder to avoid an asynchronous event loop
        MFT_REGISTER_TYPE_INFO in = {MFMediaType_Video, MFVideoFormat_H264};
        IMFActivate **activates = nullptr;
        UINT32 count = 0;
        HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER, &in, nullptr, &activates, &count);

        if (SUCCEEDED(hr) && count > 0)
          hr = activates[0]->ActivateObject(IID_PPV_ARGS(&mft_));

        for (UINT32 i = 0; i < count; ++i)
          activates[i]->Release();

        CoTaskMemFree(activates);

        if (FAILED(hr) || !mft_)
          return error = std::format("no H.264 decoder ({:08X}; Windows N editions need the Media Feature Pack)", uint32_t(hr)), false;

        ComPtr<IMFAttributes> attributes;

        if (SUCCEEDED(mft_->GetAttributes(&attributes)))
        {
          attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
          UINT32 aware = 0;

          if (SUCCEEDED(attributes->GetUINT32(MF_SA_D3D11_AWARE, &aware)) && aware)
            hardware_ = UseD3D11();
        }

        ComPtr<IMFMediaType> type;
        MFCreateMediaType(&type);
        type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);

        if (FAILED(hr = mft_->SetInputType(0, type.Get(), 0)))
          return error = std::format("the decoder refused H.264 ({:08X})", uint32_t(hr)), false;

        SelectNv12(); // Retry on stream change if frame size is unknown
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

        static std::atomic<bool> logged{false};

        if (!logged.exchange(true))
          REXLOG_INFO("[sst-movie] H.264 decoder: Media Foundation, {}", hardware_ ? "on the video hardware (DXVA)" : "in software (no DXVA for it)");

        return true;
      }

      bool Decode(const uint8_t *avcc, size_t size, Planar &out, std::string &error) override
      {
        EnterCom();

        if (!AnnexB(avcc, size, first_ ? &sps_ : nullptr, first_ ? &pps_ : nullptr, stream_))
          return error = "a NAL unit runs past the frame", false;

        first_ = false;
        ComPtr<IMFMediaBuffer> buffer;
        ComPtr<IMFSample> sample;
        BYTE *bytes = nullptr;

        if (FAILED(MFCreateMemoryBuffer(DWORD(stream_.size()), &buffer)) || FAILED(buffer->Lock(&bytes, nullptr, nullptr)))
          return error = "MFCreateMemoryBuffer failed", false;

        std::memcpy(bytes, stream_.data(), stream_.size());
        buffer->Unlock();
        buffer->SetCurrentLength(DWORD(stream_.size()));
        MFCreateSample(&sample);
        sample->AddBuffer(buffer.Get());
        sample->SetSampleTime(time_);
        sample->SetSampleDuration(kFrame);
        time_ += kFrame;

        if (const HRESULT hr = mft_->ProcessInput(0, sample.Get(), 0); FAILED(hr))
          return error = std::format("ProcessInput failed ({:08X})", uint32_t(hr)), false;

        for (int attempt = 0; attempt < 4; ++attempt)
        {
          const HRESULT hr = Output(out);

          if (hr == S_OK)
            return true;

          if (hr == MF_E_TRANSFORM_STREAM_CHANGE)
          {
            if (!SelectNv12())
              return error = "the decoder offers no NV12 output", false;

            continue;
          }

          if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT)
            return error = "no picture for the frame", false;

          return error = std::format("ProcessOutput failed ({:08X})", uint32_t(hr)), false;
        }

        return error = "the output kept changing", false;
      }

    private:
      static constexpr LONGLONG kFrame = 333667; // 100 ns units; decoder ordering only

      // Use a dedicated D3D11 device for DXVA; false if unavailable
      bool UseD3D11()
      {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};

        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels, UINT(std::size(levels)), D3D11_SDK_VERSION, &device_, nullptr, nullptr)))
          return false;

        ComPtr<ID3D10Multithread> multithread;

        if (SUCCEEDED(device_.As(&multithread)))
          multithread->SetMultithreadProtected(TRUE);

        UINT token = 0;

        if (FAILED(MFCreateDXGIDeviceManager(&token, &manager_)) || FAILED(manager_->ResetDevice(device_.Get(), token)))
          return false;

        if (FAILED(mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, ULONG_PTR(manager_.Get()))))
        {
          manager_.Reset();
          return false;
        }

        return true;
      }

      bool SelectNv12()
      {
        for (DWORD i = 0;; ++i)
        {
          ComPtr<IMFMediaType> type;

          if (FAILED(mft_->GetOutputAvailableType(0, i, &type)))
            return false;

          GUID subtype = {};

          if (SUCCEEDED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) && subtype == MFVideoFormat_NV12)
            return SUCCEEDED(mft_->SetOutputType(0, type.Get(), 0));
        }
      }

      HRESULT Output(Planar &out)
      {
        MFT_OUTPUT_STREAM_INFO info = {};
        HRESULT hr = mft_->GetOutputStreamInfo(0, &info);

        if (FAILED(hr))
          return hr;

        MFT_OUTPUT_DATA_BUFFER data = {};
        ComPtr<IMFSample> own;

        // DXVA provides samples; software fills caller buffers
        if (!(info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)))
        {
          ComPtr<IMFMediaBuffer> buffer;

          if (FAILED(hr = MFCreateMemoryBuffer(info.cbSize, &buffer)))
            return hr;

          MFCreateSample(&own);
          own->AddBuffer(buffer.Get());
          data.pSample = own.Get();
        }

        DWORD status = 0;
        hr = mft_->ProcessOutput(0, 1, &data, &status);

        if (data.pEvents)
          data.pEvents->Release();

        ComPtr<IMFSample> got;

        if (data.pSample)
          got = data.pSample;

        if (data.pSample && !own)
          data.pSample->Release(); // Transfer sample ownership to got

        if (hr != S_OK)
          return hr;

        return got && Copy(got.Get(), out) ? S_OK : E_FAIL;
      }

      // Split NV12 into Y, U and V planes
      bool Copy(IMFSample *sample, Planar &out)
      {
        ComPtr<IMFMediaType> type;
        UINT32 w = 0, h = 0;

        if (FAILED(mft_->GetOutputCurrentType(0, &type)) || FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h)) || !w || !h)
          return false;

        UINT32 rows = h; // Surface height may exceed picture height
        MFVideoArea area = {};

        if (SUCCEEDED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8 *>(&area), sizeof(area), nullptr)) && area.Area.cx > 0 && area.Area.cy > 0)
        {
          w = UINT32(area.Area.cx);
          h = UINT32(area.Area.cy);
        }

        ComPtr<IMFMediaBuffer> buffer;

        if (FAILED(sample->GetBufferByIndex(0, &buffer)))
          return false;

        ComPtr<IMFDXGIBuffer> dxgi;
        ComPtr<ID3D11Texture2D> texture;

        if (SUCCEEDED(buffer.As(&dxgi)) && SUCCEEDED(dxgi->GetResource(IID_PPV_ARGS(&texture))))
        {
          D3D11_TEXTURE2D_DESC desc = {};
          texture->GetDesc(&desc);
          rows = desc.Height;
        }

        BYTE *base = nullptr;
        LONG pitch = 0;
        ComPtr<IMF2DBuffer> two_d;
        bool locked_2d = false;

        if (SUCCEEDED(buffer.As(&two_d)) && SUCCEEDED(two_d->Lock2D(&base, &pitch)))
          locked_2d = true;
        else
        {
          DWORD length = 0;

          if (FAILED(buffer->Lock(&base, nullptr, &length)))
            return false;

          UINT32 stride = 0;
          pitch = SUCCEEDED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)) ? LONG(int32_t(stride)) : LONG(w);
        }

        const bool ok = pitch > 0 && UINT32(pitch) >= w && w >= 2 && h >= 2;

        if (ok)
        {
          const int cw = int(w / 2), ch = int(h / 2);
          out.width = int(w);
          out.height = int(h);
          out.y.resize(size_t(w) * h);
          out.u.resize(size_t(cw) * ch);
          out.v.resize(size_t(cw) * ch);

          for (UINT32 r = 0; r < h; ++r)
            std::memcpy(&out.y[size_t(r) * w], base + size_t(r) * pitch, w);

          const BYTE *uv = base + size_t(rows) * pitch;

          for (int r = 0; r < ch; ++r)
          {
            const BYTE *src = uv + size_t(r) * pitch;
            uint8_t *u = &out.u[size_t(r) * cw], *v = &out.v[size_t(r) * cw];

            for (int c = 0; c < cw; ++c)
            {
              u[c] = src[2 * c];
              v[c] = src[2 * c + 1];
            }
          }
        }

        if (locked_2d)
          two_d->Unlock2D();
        else
          buffer->Unlock();

        return ok;
      }

      ComPtr<IMFTransform> mft_;
      ComPtr<ID3D11Device> device_;
      ComPtr<IMFDXGIDeviceManager> manager_;
      std::vector<uint8_t> sps_, pps_, stream_;
      LONGLONG time_ = 0;
      bool first_ = true, hardware_ = false;
    };
  }

  std::unique_ptr<HwDecoder> CreateHwDecoder(const std::vector<uint8_t> &sps, const std::vector<uint8_t> &pps, std::string &error)
  {
    auto decoder = std::make_unique<MfDecoder>();

    if (!decoder->Init(sps, pps, error))
      return nullptr;

    return decoder;
  }
}
#endif