#include <iostream>
#include <unistd.h>
#include <atomic>
#include <cstdarg>
#include <cstdlib>
#include <cstdio>
#include <mutex>
#include <string>

#include <dshow.h>
#include <amvideo.h>
#include <dvdmedia.h>
#include <qedit.h>
#include <mmsystem.h>

#include "camera_windows.hpp"
#include "_cgo_export.h"

static const uint32_t FOURCC_NV12 = 0x3231564E; // 'NV12'
static const uint32_t FOURCC_YUY2 = 0x32595559; // 'YUY2'

static bool dshowTraceEnabled()
{
  static int enabled = -1;
  if (enabled == -1)
  {
    const char* v = getenv("SHARKBITE_DSHOW_TRACE");
    enabled = (v != nullptr && v[0] == '1') ? 1 : 0;
  }
  return enabled == 1;
}

static std::string dshowTraceFilePath()
{
  const char* p = getenv("SHARKBITE_DSHOW_TRACE_FILE");
  if (p != nullptr && p[0] != '\0')
    return std::string(p);

  const char* tmp = getenv("TEMP");
  if (tmp != nullptr && tmp[0] != '\0')
    return std::string(tmp) + "\\sharkbite-dshow-trace.log";

  return "sharkbite-dshow-trace.log";
}

static void dshowTracef(const char* fmt, ...)
{
  if (!dshowTraceEnabled())
    return;

  static std::mutex mu;
  static FILE* fp = nullptr;
  static bool pathLogged = false;

  char buf[2048];
  va_list args;
  va_start(args, fmt);
  vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);

  std::lock_guard<std::mutex> lock(mu);
  if (fp == nullptr)
  {
    std::string path = dshowTraceFilePath();
    fp = fopen(path.c_str(), "a");
    if (fp != nullptr && !pathLogged)
    {
      fprintf(fp, "mediadevices/dshow-cpp: trace file %s\n", path.c_str());
      fflush(fp);
      pathLogged = true;
    }
  }

  if (fp != nullptr)
  {
    fprintf(fp, "mediadevices/dshow-cpp: %s\n", buf);
    fflush(fp);
  }
}

static HRESULT findStreamConfig(
    ICaptureGraphBuilder2* captureGraph,
    IBaseFilter* captureFilter,
    IAMStreamConfig** streamConfig,
    bool preferPreview)
{
  if (captureGraph == nullptr || captureFilter == nullptr || streamConfig == nullptr)
    return E_POINTER;

  *streamConfig = nullptr;
  const GUID* firstCategory = preferPreview ? &PIN_CATEGORY_PREVIEW : &PIN_CATEGORY_CAPTURE;
  const GUID* secondCategory = preferPreview ? &PIN_CATEGORY_CAPTURE : &PIN_CATEGORY_PREVIEW;

  HRESULT hr = captureGraph->FindInterface(
      firstCategory,
      &MEDIATYPE_Video,
      captureFilter,
      IID_IAMStreamConfig,
      (void**)streamConfig);
  if (SUCCEEDED(hr) && *streamConfig != nullptr)
    return hr;

  // Some virtual cameras expose preview pin semantics only, while many
  // hardware cameras expose capture pin semantics.
  return captureGraph->FindInterface(
      secondCategory,
      &MEDIATYPE_Video,
      captureFilter,
      IID_IAMStreamConfig,
      (void**)streamConfig);
}

// freeMediaType frees an AM_MEDIA_TYPE* allocated by GetStreamCaps.
static void freeMediaType(AM_MEDIA_TYPE* mt)
{
  if (mt->cbFormat != 0)
    CoTaskMemFree(mt->pbFormat);
  if (mt->pUnk != nullptr)
    mt->pUnk->Release();
  CoTaskMemFree(mt);
}


imageProp* getProp(camera* cam, int i)
{
  return &cam->props[i];
}

char* getName(cameraList* list, int i)
{
  return list->name[i];
}

char* getFriendlyName(cameraList* list, int i)
{
  return list->friendlyName[i];
}


// printErr shows string representation of HRESULT.
// This is for debugging.
void printErr(HRESULT hr)
{
  char buf[128];
  AMGetErrorTextA(hr, buf, 128);
  fprintf(stderr, "%s\n", buf);
}

// getCameraName returns the display name (device path) of the device.
// returned pointer must be released by free() after use.
char* getCameraName(IMoniker* moniker)
{
  LPOLESTR name;
  if (FAILED(moniker->GetDisplayName(nullptr, nullptr, &name)))
    return nullptr;

  std::string nameStr = utf16Decode(name);
  char* ret = (char*)malloc(nameStr.size() + 1);
  memcpy(ret, nameStr.c_str(), nameStr.size() + 1);

  LPMALLOC comalloc;
  CoGetMalloc(1, &comalloc);
  comalloc->Free(name);

  return ret;
}

// getDeviceFriendlyName returns the human-readable name of the device via IPropertyBag.
// Returns nullptr if the friendly name is not available.
// returned pointer must be released by free() after use.
static char* getDeviceFriendlyName(IMoniker* moniker)
{
  IPropertyBag* propBag = nullptr;
  if (FAILED(moniker->BindToStorage(0, 0, IID_IPropertyBag, (void**)&propBag)))
    return nullptr;

  VARIANT varName;
  VariantInit(&varName);
  if (FAILED(propBag->Read(L"FriendlyName", &varName, 0)))
  {
    VariantClear(&varName);
    propBag->Release();
    return nullptr;
  }

  std::string nameStr = utf16Decode(varName.bstrVal);
  VariantClear(&varName);
  propBag->Release();

  char* ret = (char*)malloc(nameStr.size() + 1);
  memcpy(ret, nameStr.c_str(), nameStr.size() + 1);
  return ret;
}

// listCamera stores information of the devices to cameraList*.
int listCamera(cameraList* list, const char** errstr)
{
  ICreateDevEnum* sysDevEnum = nullptr;
  IEnumMoniker* enumMon = nullptr;

  if (FAILED(CoCreateInstance(
          CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC,
          IID_ICreateDevEnum, (void**)&sysDevEnum)))
  {
    *errstr = errEnumDevice;
    goto fail;
  }

  if (FAILED(sysDevEnum->CreateClassEnumerator(
          CLSID_VideoInputDeviceCategory, &enumMon, 0)))
  {
    *errstr = errEnumDevice;
    goto fail;
  }

  safeRelease(&sysDevEnum);

  if (enumMon == nullptr)
  {
    list->num = 0;
    list->name = nullptr;
    list->friendlyName = nullptr;
    return 0;
  }

  {
    IMoniker* moniker;
    list->num = 0;
    while (enumMon->Next(1, &moniker, nullptr) == S_OK)
    {
      moniker->Release();
      list->num++;
    }

    enumMon->Reset();
    list->name = new char*[list->num];
    list->friendlyName = new char*[list->num];

    int i = 0;
    while (enumMon->Next(1, &moniker, nullptr) == S_OK)
    {
      list->name[i] = getCameraName(moniker);
      list->friendlyName[i] = getDeviceFriendlyName(moniker);
      moniker->Release();
      i++;
    }
  }

  safeRelease(&enumMon);
  return 0;

fail:
  safeRelease(&sysDevEnum);
  safeRelease(&enumMon);
  return 1;
}

// freeCameraList frees all resources stored in cameraList*.
int freeCameraList(cameraList* list, const char** errstr)
{
  if (list->name != nullptr)
  {
    for (int i = 0; i < list->num; ++i)
    {
      free(list->name[i]);
    }
    delete[] list->name;
  }
  if (list->friendlyName != nullptr)
  {
    for (int i = 0; i < list->num; ++i)
    {
      free(list->friendlyName[i]);
    }
    delete[] list->friendlyName;
  }
  return 0;
}

// selectCamera stores pointer to the selected device IMoniker* according to the configs in camera*.
int selectCamera(camera* cam, IMoniker** monikerSelected, const char** errstr)
{
  ICreateDevEnum* sysDevEnum = nullptr;
  IEnumMoniker* enumMon = nullptr;

  if (FAILED(CoCreateInstance(
          CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC,
          IID_ICreateDevEnum, (void**)&sysDevEnum)))
  {
    *errstr = errEnumDevice;
    goto fail;
  }

  if (FAILED(sysDevEnum->CreateClassEnumerator(
          CLSID_VideoInputDeviceCategory, &enumMon, 0)))
  {
    *errstr = errEnumDevice;
    goto fail;
  }

  safeRelease(&sysDevEnum);

  if (enumMon == nullptr)
  {
    *errstr = errEnumDevice;
    return 0;
  }

  {
    IMoniker* moniker;
    while (enumMon->Next(1, &moniker, nullptr) == S_OK)
    {
      char* name = getCameraName(moniker);
      if (strcmp(cam->name, name) != 0)
      {
        free(name);
        safeRelease(&moniker);
        continue;
      }
      free(name);
      *monikerSelected = moniker;
      safeRelease(&enumMon);
      return 1;
    }
  }

  safeRelease(&enumMon);
  return 0;

fail:
  safeRelease(&sysDevEnum);
  safeRelease(&enumMon);
  // Signal failure. Callers treat non-zero as success.
  return 0;
}

// listResolution stores list of the device to camera*.
int listResolution(camera* cam, const char** errstr)
{
  cam->props = nullptr;

  IMoniker* moniker = nullptr;
  IGraphBuilder* graphBuilder = nullptr;
  IBaseFilter* captureFilter = nullptr;
  ICaptureGraphBuilder2* captureGraph = nullptr;
  IAMStreamConfig* config = nullptr;

  if (!selectCamera(cam, &moniker, errstr))
  {
    goto fail;
  }

  if (moniker == nullptr)
  {
    *errstr = errEnumDevice;
    goto fail;
  }

  if (FAILED(moniker->BindToObject(0, 0, IID_IBaseFilter, (void**)&captureFilter)))
  {
    *errstr = errEnumDevice;
    goto fail;
  }
  safeRelease(&moniker);

  if (FAILED(CoCreateInstance(
          CLSID_FilterGraph, nullptr, CLSCTX_INPROC,
          IID_IGraphBuilder, (void**)&graphBuilder)))
  {
    *errstr = errGraphBuilder;
    goto fail;
  }

  if (FAILED(CoCreateInstance(
          CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC,
          IID_ICaptureGraphBuilder2, (void**)&captureGraph)))
  {
    *errstr = errGraphBuilder;
    goto fail;
  }

  if (FAILED(captureGraph->SetFiltergraph(graphBuilder)))
  {
    *errstr = errGraphBuilder;
    goto fail;
  }

  if (FAILED(graphBuilder->AddFilter(captureFilter, L"capture")))
  {
    *errstr = errAddFilter;
    goto fail;
  }

  // Getting IAMStreamConfig is stub on Wine. Requires real Windows.
  if (FAILED(findStreamConfig(captureGraph, captureFilter, &config, false)))
  {
    *errstr = errGetConfig;
    goto fail;
  }

  {
    int count = 0, size = 0;
    if (FAILED(config->GetNumberOfCapabilities(&count, &size)))
    {
      *errstr = errGetConfig;
      goto fail;
    }
    cam->props = new imageProp[count];

    int iProp = 0;
    for (int i = 0; i < count; ++i)
    {
      VIDEO_STREAM_CONFIG_CAPS caps;
      AM_MEDIA_TYPE* mediaType;
      if (FAILED(config->GetStreamCaps(i, &mediaType, (BYTE*)&caps)))
        continue;

      if (mediaType->majortype != MEDIATYPE_Video ||
          mediaType->pbFormat == nullptr)
      {
        freeMediaType(mediaType);
        continue;
      }

      int width = 0;
      int height = 0;
      uint32_t fcc = 0;
      if (mediaType->formattype == FORMAT_VideoInfo)
      {
        VIDEOINFOHEADER* videoInfoHdr = (VIDEOINFOHEADER*)mediaType->pbFormat;
        width = videoInfoHdr->bmiHeader.biWidth;
        height = videoInfoHdr->bmiHeader.biHeight;
      }
      else if (mediaType->formattype == FORMAT_VideoInfo2)
      {
        VIDEOINFOHEADER2* videoInfoHdr = (VIDEOINFOHEADER2*)mediaType->pbFormat;
        width = videoInfoHdr->bmiHeader.biWidth;
        height = videoInfoHdr->bmiHeader.biHeight;
      }
      else
      {
        freeMediaType(mediaType);
        continue;
      }

      // Use subtype.Data1 for FourCC; some drivers expose 0 in biCompression.
      fcc = (uint32_t)mediaType->subtype.Data1;

      // biHeight can be negative (top-down). Normalize to a positive size.
      if (width < 0)
        width = -width;
      if (height < 0)
        height = -height;

      cam->props[iProp].width = width;
      cam->props[iProp].height = height;
      cam->props[iProp].fcc = fcc;
      iProp++;
      freeMediaType(mediaType);
    }
    cam->numProps = iProp;
  }
  safeRelease(&config);
  safeRelease(&graphBuilder);
  safeRelease(&captureGraph);
  safeRelease(&captureFilter);
  safeRelease(&moniker);
  return 0;

fail:
  safeRelease(&config);
  safeRelease(&graphBuilder);
  safeRelease(&captureGraph);
  safeRelease(&captureFilter);
  safeRelease(&moniker);
  return 1;
}

// openCamera opens a camera and stores interface handler to camera*.
// camera* should be freed by freeCamera() after use.
int openCamera(camera* cam, const char** errstr)
{
  cam->grabber = nullptr;
  cam->mediaControl = nullptr;
  cam->callback = nullptr;

  IMoniker* moniker = nullptr;
  IGraphBuilder* graphBuilder = nullptr;
  ICaptureGraphBuilder2* captureGraph = nullptr;
  IBaseFilter* captureFilter = nullptr;
  IMediaControl* mediaControl = nullptr;
  IBaseFilter* grabberFilter = nullptr;
  ISampleGrabber* grabber = nullptr;
  IBaseFilter* nullFilter = nullptr;
  HRESULT hr = S_OK;
  const bool softwareDevice = (cam->name != nullptr && strncmp(cam->name, "@device:sw:", 11) == 0);
  const GUID* firstCategory = nullptr;
  const GUID* secondCategory = nullptr;
  const char* firstCategoryName = nullptr;
  const char* secondCategoryName = nullptr;

  if (!selectCamera(cam, &moniker, errstr))
  {
    goto fail;
  }

  if (moniker == nullptr)
  {
    *errstr = errEnumDevice;
    goto fail;
  }

  if (FAILED(moniker->BindToObject(0, 0, IID_IBaseFilter, (void**)&captureFilter)))
  {
    *errstr = errEnumDevice;
    goto fail;
  }
  safeRelease(&moniker);

  if (FAILED(CoCreateInstance(
          CLSID_FilterGraph, nullptr, CLSCTX_INPROC,
          IID_IGraphBuilder, (void**)&graphBuilder)))
  {
    *errstr = errGraphBuilder;
    goto fail;
  }

  if (FAILED(graphBuilder->QueryInterface(
          IID_IMediaControl, (void**)&mediaControl)))
  {
    *errstr = errNoControl;
    goto fail;
  }

  if (FAILED(CoCreateInstance(
          CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC,
          IID_ICaptureGraphBuilder2, (void**)&captureGraph)))
  {
    *errstr = errGraphBuilder;
    goto fail;
  }

  if (FAILED(captureGraph->SetFiltergraph(graphBuilder)))
  {
    *errstr = errGraphBuilder;
    goto fail;
  }

  if (FAILED(graphBuilder->AddFilter(captureFilter, L"capture")))
  {
    *errstr = errAddFilter;
    goto fail;
  }

  // Configure the capture pin format via IAMStreamConfig so the pin
  // negotiation succeeds for both FORMAT_VideoInfo and FORMAT_VideoInfo2.
  {
    IAMStreamConfig* streamConfig = nullptr;
    if (SUCCEEDED(findStreamConfig(captureGraph, captureFilter, &streamConfig, softwareDevice)) &&
        streamConfig != nullptr)
    {
      int count = 0, size = 0;
      if (SUCCEEDED(streamConfig->GetNumberOfCapabilities(&count, &size)))
      {
        for (int i = 0; i < count; ++i)
        {
          VIDEO_STREAM_CONFIG_CAPS caps;
          AM_MEDIA_TYPE* mt = nullptr;
          if (FAILED(streamConfig->GetStreamCaps(i, &mt, (BYTE*)&caps)))
            continue;

          if (mt->majortype != MEDIATYPE_Video || mt->pbFormat == nullptr)
          {
            freeMediaType(mt);
            continue;
          }

          BITMAPINFOHEADER* bmi = nullptr;
          if (mt->formattype == FORMAT_VideoInfo)
            bmi = &((VIDEOINFOHEADER*)mt->pbFormat)->bmiHeader;
          else if (mt->formattype == FORMAT_VideoInfo2)
            bmi = &((VIDEOINFOHEADER2*)mt->pbFormat)->bmiHeader;

          if (bmi != nullptr &&
              bmi->biWidth == cam->width &&
              bmi->biHeight == cam->height &&
              mt->subtype.Data1 == cam->fcc)
          {
            // Explicitly set frame interval; some virtual cameras expose
            // unstable/default cadence if this remains unspecified.
            if (cam->fps > 0)
            {
              REFERENCE_TIME rt = 10000000LL / cam->fps; // 100ns units
              if (mt->formattype == FORMAT_VideoInfo)
              {
                VIDEOINFOHEADER* vih = (VIDEOINFOHEADER*)mt->pbFormat;
                vih->AvgTimePerFrame = rt;
              }
              else if (mt->formattype == FORMAT_VideoInfo2)
              {
                VIDEOINFOHEADER2* vih2 = (VIDEOINFOHEADER2*)mt->pbFormat;
                vih2->AvgTimePerFrame = rt;
              }
            }
            streamConfig->SetFormat(mt);
            freeMediaType(mt);
            break;
          }
          freeMediaType(mt);
        }
      }
      safeRelease(&streamConfig);
    }
  }

  if (FAILED(CoCreateInstance(
          CLSID_SampleGrabber, nullptr, CLSCTX_INPROC,
          IID_IBaseFilter, (void**)&grabberFilter)))
  {
    *errstr = errGrabber;
    goto fail;
  }

  if (FAILED(grabberFilter->QueryInterface(IID_ISampleGrabber, (void**)&grabber)))
  {
    *errstr = errGrabber;
    goto fail;
  }

  {
    AM_MEDIA_TYPE mediaType;
    memset(&mediaType, 0, sizeof(mediaType));
    mediaType.majortype = MEDIATYPE_Video;
    if (cam->fcc == FOURCC_NV12)
      mediaType.subtype = MEDIASUBTYPE_NV12;
    else
      mediaType.subtype = MEDIASUBTYPE_YUY2;
    // formattype left as GUID_NULL (wildcard) - accepts both VideoInfo and VideoInfo2
    if (FAILED(grabber->SetMediaType(&mediaType)))
    {
      *errstr = errGrabber;
      goto fail;
    }
  }

  if (FAILED(graphBuilder->AddFilter(grabberFilter, L"grabber")))
  {
    *errstr = errAddFilter;
    goto fail;
  }

  if (FAILED(CoCreateInstance(
          CLSID_NullRenderer, nullptr, CLSCTX_INPROC,
          IID_IBaseFilter, (void**)&nullFilter)))
  {
    *errstr = errTerminator;
    goto fail;
  }

  if (FAILED(graphBuilder->AddFilter(nullFilter, L"bull")))
  {
    *errstr = errAddFilter;
    goto fail;
  }

  firstCategory = softwareDevice ? &PIN_CATEGORY_PREVIEW : &PIN_CATEGORY_CAPTURE;
  secondCategory = softwareDevice ? &PIN_CATEGORY_CAPTURE : &PIN_CATEGORY_PREVIEW;
  firstCategoryName = softwareDevice ? "preview" : "capture";
  secondCategoryName = softwareDevice ? "capture" : "preview";

  hr = captureGraph->RenderStream(
      firstCategory,
      &MEDIATYPE_Video,
      captureFilter,
      grabberFilter,
      nullFilter);
  if (FAILED(hr))
  {
    dshowTracef(
        "render %s stream failed hr=0x%08lx; trying %s",
        firstCategoryName,
        (unsigned long)hr,
        secondCategoryName);
    hr = captureGraph->RenderStream(
        secondCategory,
        &MEDIATYPE_Video,
        captureFilter,
        grabberFilter,
        nullFilter);
    if (FAILED(hr))
    {
      dshowTracef("render %s stream failed hr=0x%08lx", secondCategoryName, (unsigned long)hr);
      *errstr = errConnectFilters;
      goto fail;
    }
    dshowTracef("render %s stream ok", secondCategoryName);
  }
  else
  {
    dshowTracef("render %s stream ok", firstCategoryName);
  }

  safeRelease(&nullFilter);
  safeRelease(&captureFilter);
  safeRelease(&grabberFilter);
  safeRelease(&captureGraph);
  safeRelease(&graphBuilder);

  {
    SampleGrabberCallback* cb = new SampleGrabberCallback(cam);
    // DirectShow callback mode:
    // - mode 0: SampleCB
    // - mode 1: BufferCB
    //
    // For software/virtual cameras (e.g. OBS Virtual Camera), prefer
    // BufferCB mode. Some virtual sources emit only an initial sample in
    // SampleCB mode and then stall.
    int callbackMode = 0;
    if (cam->name != nullptr && strncmp(cam->name, "@device:sw:", 11) == 0)
    {
      callbackMode = 1;
    }
    dshowTracef(
        "set callback mode label=%s mode=%d",
        cam->name ? cam->name : "(nil)",
        callbackMode);
    if (FAILED(grabber->SetCallback(cb, callbackMode)))
    {
      delete cb;
      *errstr = errGrabber;
      goto fail;
    }

    grabber->SetOneShot(FALSE);
    grabber->SetBufferSamples(FALSE);
    if (FAILED(mediaControl->Run()))
    {
      grabber->SetCallback(nullptr, 1);
      delete cb;
      *errstr = errNoControl;
      goto fail;
    }

    cam->grabber = (void*)grabber;
    cam->mediaControl = (void*)mediaControl;
    cam->callback = (void*)cb;

    OAFilterState state;
    if (SUCCEEDED(mediaControl->GetState(5000, &state)))
    {
      dshowTracef(
          "media run ok label=%s state=%ld req=%dx%d fcc=0x%08x",
          cam->name ? cam->name : "(nil)",
          (long)state,
          cam->width,
          cam->height,
          cam->fcc);
    }
    else
    {
      dshowTracef(
          "media run ok label=%s state=(unknown) req=%dx%d fcc=0x%08x",
          cam->name ? cam->name : "(nil)",
          cam->width,
          cam->height,
          cam->fcc);
    }
  }

  return 0;

fail:
  safeRelease(&nullFilter);
  safeRelease(&grabber);
  safeRelease(&grabberFilter);
  safeRelease(&mediaControl);
  safeRelease(&captureFilter);
  safeRelease(&captureGraph);
  safeRelease(&graphBuilder);
  safeRelease(&moniker);
  return 1;
}

// SampleCB is not used in this app.
HRESULT SampleGrabberCallback::SampleCB(double sampleTime, IMediaSample* sample)
{
  if (sample == nullptr)
    return S_OK;

  BYTE* buf = nullptr;
  if (FAILED(sample->GetPointer(&buf)) || buf == nullptr)
    return S_OK;

  LONG len = sample->GetActualDataLength();
  return BufferCB(sampleTime, buf, len);
}

// BufferCB receives image from DirectShow.
HRESULT SampleGrabberCallback::BufferCB(double sampleTime, BYTE* buf, LONG len)
{
  static std::atomic<uint64_t> callbackCount{0};
  static std::atomic<uint64_t> shortFrameCount{0};

  if (cam_ == nullptr || cam_->buf == 0 || cam_->width <= 0 || cam_->height <= 0 || buf == nullptr || len <= 0)
  {
    return S_OK;
  }

  uint64_t cb = callbackCount.fetch_add(1) + 1;
  if (dshowTraceEnabled() && (cb <= 20 || cb % 30 == 0))
  {
    dshowTracef(
        "buffercb frame label=%s count=%llu sampleTime=%.3f len=%ld",
        cam_->name ? cam_->name : "(nil)",
        (unsigned long long)cb,
        sampleTime,
        (long)len);
  }

  BYTE* gobuf = (BYTE*)cam_->buf;
  const int nPix = cam_->width * cam_->height;
  if (nPix <= 0 || cam_->width > 16384 || cam_->height > 16384)
  {
    return S_OK;
  }

  if (cam_->fcc == FOURCC_NV12)
  {
    const int expected = nPix + nPix / 2;
    if (len < expected)
    {
      // Some drivers can emit short frames during startup/reconfigure.
      uint64_t drops = shortFrameCount.fetch_add(1) + 1;
      if (dshowTraceEnabled() && (drops <= 3 || drops % 60 == 0))
      {
        dshowTracef(
            "buffercb short nv12 label=%s len=%ld expected>=%d drops=%llu",
            cam_->name ? cam_->name : "(nil)",
            (long)len,
            expected,
            (unsigned long long)drops);
      }
      return S_OK;
    }
    // NV12: Y plane (nPix bytes) + interleaved UV plane (nPix/2 bytes).
    // Convert to I420 planar: Y + U + V separate planes.
    memcpy(gobuf, buf, nPix);
    BYTE* uv = buf + nPix;
    int ui = nPix;
    int vi = nPix + nPix / 4;
    for (int i = 0; i < nPix / 2; i += 2)
    {
      gobuf[ui++] = uv[i];
      gobuf[vi++] = uv[i + 1];
    }
  }
  else
  {
    const int expected = nPix * 2;
    if (len < expected)
    {
      // Avoid reading beyond callback buffer on short startup frames.
      uint64_t drops = shortFrameCount.fetch_add(1) + 1;
      if (dshowTraceEnabled() && (drops <= 3 || drops % 60 == 0))
      {
        dshowTracef(
            "buffercb short yuy2 label=%s len=%ld expected>=%d drops=%llu",
            cam_->name ? cam_->name : "(nil)",
            (long)len,
            expected,
            (unsigned long long)drops);
      }
      return S_OK;
    }
    // YUY2: packed YUYV. Convert to I422 planar.
    int yi = 0;
    int cbi = nPix;
    int cri = cbi + cbi / 2;
    for (int y = 0; y < cam_->height; ++y)
    {
      int j = y * cam_->width * 2;
      for (int x = 0; x < cam_->width / 2; ++x)
      {
        gobuf[yi] = buf[j];
        gobuf[cbi] = buf[j + 1];
        gobuf[yi + 1] = buf[j + 2];
        gobuf[cri] = buf[j + 3];
        j += 4;
        yi += 2;
        cbi++;
        cri++;
      }
    }
  }

  imageCallback((size_t)cam_);
  return S_OK;
}

// freeCamera closes device and frees all resources allocated by openCamera().
void freeCamera(camera* cam)
{
  if (cam == nullptr)
    return;

  // Stop sample callbacks before releasing graph components.
  if (cam->grabber)
    ((ISampleGrabber*)cam->grabber)->SetCallback(nullptr, 1);

  if (cam->mediaControl)
    ((IMediaControl*)cam->mediaControl)->Stop();

  safeRelease((ISampleGrabber**)&cam->grabber);
  safeRelease((IMediaControl**)&cam->mediaControl);

  if (cam->callback)
  {
    ((SampleGrabberCallback*)cam->callback)->Release();
    cam->callback = nullptr;
  }

  if (cam->props)
  {
    delete[] cam->props;
    cam->props = nullptr;
  }
}

// utf16Decode returns UTF-8 string from UTF-16 string.
std::string utf16Decode(LPOLESTR olestr)
{
  std::wstring wstr(olestr);
  const int len = WideCharToMultiByte(
      CP_UTF8, 0,
      wstr.data(), (int)wstr.size(),
      nullptr, 0, nullptr, nullptr);
  std::string str(len, 0);
  WideCharToMultiByte(
      CP_UTF8, 0,
      wstr.data(), (int)wstr.size(),
      (LPSTR)str.data(), len, nullptr, nullptr);
  return str;
}

// getPin is a helper to get I/O pin of DirectShow filter.
IPin* getPin(IBaseFilter* filter, PIN_DIRECTION dir)
{
  IEnumPins* enumPins;
  if (FAILED(filter->EnumPins(&enumPins)))
    return nullptr;

  IPin* pin;
  while (enumPins->Next(1, &pin, nullptr) == S_OK)
  {
    PIN_DIRECTION d;
    pin->QueryDirection(&d);
    if (d == dir)
    {
      enumPins->Release();
      return pin;
    }
    pin->Release();
  }
  enumPins->Release();
  return nullptr;
}
