// Experimental H.264/HEVC VLD, D3D11.1 video DDI (x64).
#include <dxva.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <stddef.h>
#ifndef IP_UNICAST_IF
#define IP_UNICAST_IF 31 // ws2ipdef.h, missing in older MinGW-w64
#endif
#include <stdio.h>
#include "util/box.h"
#include "SharedFrame.inc"
namespace n6 {
// The companion VA-API worker reads the packed DDI fields directly. Refuse
// to compile against an incompatible SDK layout.
static_assert(sizeof(DXVA_PicParams_H264) == 1040 && sizeof(DXVA_Qmatrix_H264) == 224 &&
              sizeof(DXVA_Slice_H264_Short) == 10);
static_assert(offsetof(DXVA_PicParams_H264, RefFrameList) == 16 &&
              offsetof(DXVA_PicParams_H264, CurrFieldOrderCnt) == 32 &&
              offsetof(DXVA_PicParams_H264, FrameNumList) == 176 &&
              offsetof(DXVA_PicParams_H264, frame_num) == 214 &&
              offsetof(DXVA_PicParams_H264, deblocking_filter_control_present_flag) == 225);

static_assert(sizeof(DXVA_PicParams_HEVC) == 232 && sizeof(DXVA_Qmatrix_HEVC) == 1000 &&
              sizeof(DXVA_Slice_HEVC_Short) == 10);
static_assert(offsetof(DXVA_PicParams_HEVC, dwCodingParamToolFlags) == 24 &&
              offsetof(DXVA_PicParams_HEVC, CurrPicOrderCntVal) == 120 &&
              offsetof(DXVA_PicParams_HEVC, RefPicList) == 124 &&
              offsetof(DXVA_PicParams_HEVC, PicOrderCntValList) == 140 &&
              offsetof(DXVA_PicParams_HEVC, RefPicSetStCurrBefore) == 200);

using Dev = D3D10DDI_HDEVICE;
using Desc = D3D11_1DDI_VIDEO_DECODER_DESC;
using Config = D3D11_1DDI_VIDEO_DECODER_CONFIG;
using Create = D3D11_1DDIARG_CREATEVIDEODECODER;
using View = D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW;
using HV = D3D11_1DDI_HVIDEODECODEROUTPUTVIEW;
using HD = D3D11_1DDI_HDECODE;
using Buf = D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC;
using Info = D3D11_1DDI_VIDEO_DECODER_BUFFER_INFO;
static const GUID avc = {
    0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
static const GUID main8 = {
    0x5b11d51b, 0x2f4c, 0x4452, {0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0}};
static const GUID main10 = {
    0x107af0e0, 0xef1a, 0x4d19, {0xab, 0xa8, 0x67, 0xa1, 0x63, 0x07, 0x3d, 0x13}};
static const GUID clear = {
    0x1b81bed0, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
static bool enabled() {
   return yttrium_gdi_debug_get_bool_option("D3D10UMD_YTTRIUM_AVC", false) &&
          yttrium_gdi_debug_get_bool_option("D3D10UMD_YTTRIUM_NV12", false);
}
static bool hevc_enabled() {
   return yttrium_gdi_debug_get_bool_option("D3D10UMD_YTTRIUM_HEVC", false);
}
enum Codec : UINT { AVC = 0x31435641, HEVC8 = 0x38435648, HEVC10 = 0x41435648 };
static Codec codec(const GUID &g) {
   if (IsEqualGUID(g, avc))
      return AVC;
   if (hevc_enabled()) {
      if (IsEqualGUID(g, main8))
         return HEVC8;
      if (IsEqualGUID(g, main10))
         return HEVC10;
   }
   return Codec{};
}
static bool supports(const GUID &g, DXGI_FORMAT f) {
   Codec c = codec(g);
   return c && f == (c == HEVC10 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12);
}
static void log(const char *fmt, ...) {
   char value[2] = {};
   if (GetEnvironmentVariableA("N6_AVC_TRACE", value, 2) != 1 || *value != '1')
      return;
   FILE *f = stderr;
   va_list args;
   va_start(args, fmt);
   vfprintf(f, fmt, args);
   va_end(args);
   fputc('\n', f);
   fflush(f);
}
struct Output {
   Resource *tex;
   UINT layer;
   Codec mode;
};
struct Session {
   UINT w, h, maxw, maxh;
   Codec mode;
   Output *out;
   SOCKET s;
   unsigned frames;
   uint8_t *staging;
   UINT capacity;
   long long waitTicks, uploadTicks;
   bool submitted;
   pgs::Mapping mapping;
   uint8_t *slot;
};
static bool valid(const Desc *d) {
   return d && supports(d->Guid, d->OutputFormat) && d->SampleWidth >= 32 &&
          d->SampleWidth <= 3840 && d->SampleHeight >= 32 && d->SampleHeight <= 2176;
}
static void APIENTRY profiles(Dev, UINT *n) {
   *n = hevc_enabled() ? 3 : 1;
   log("profiles");
}
static void APIENTRY profile(Dev, UINT i, GUID *v) {
   *v = {};
   if (!i)
      *v = avc;
   else if (hevc_enabled() && i <= 2)
      *v = i == 1 ? main8 : main10;
}
static void APIENTRY check(Dev, const GUID *g, DXGI_FORMAT f, BOOL *ok) {
   *ok = g && supports(*g, f);
}
static void APIENTRY configs(Dev, const Desc *d, UINT *n) {
   *n = valid(d);
   log("config count %ux%u fmt=%u n=%u", d->SampleWidth, d->SampleHeight, d->OutputFormat, *n);
}
static void APIENTRY config(Dev, const Desc *d, UINT i, Config *c) {
   *c = {};
   if (i || !valid(d))
      return;
   c->guidConfigBitstreamEncryption = c->guidConfigMBcontrolEncryption =
       c->guidConfigResidDiffEncryption = clear;
   c->ConfigBitstreamRaw = codec(d->Guid) == AVC ? 2 : 1;
   c->ConfigMinRenderTargetBuffCount = 16;
}
static constexpr unsigned maxbs = 4u << 20;
// The runtime maps the four compressed-data buffers with WRITE_DISCARD.
// USAGE_DEFAULT fails decoder creation at the very first buffer.
static const Info buffers[] = {
    {D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS, 4096, D3D10_DDI_USAGE_DYNAMIC},
    {D3D11_1DDI_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX, 4096, D3D10_DDI_USAGE_DYNAMIC},
    {D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL, 65536, D3D10_DDI_USAGE_DYNAMIC},
    {D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM, maxbs, D3D10_DDI_USAGE_DYNAMIC}};
static void APIENTRY types(Dev, const Desc *d, UINT *n) {
   *n = valid(d) ? 4 : 0;
   log("buffers %u", *n);
}
static void APIENTRY info(Dev, const Desc *, UINT i, Info *b) {
   *b = i < 4 ? buffers[i] : Info{};
   log("info %u", i);
}
static bool start(Session *);
static SIZE_T APIENTRY size(Dev, const Create *) { return sizeof(Session); }
static HRESULT APIENTRY create(Dev, const Create *c, HD h, D3D11_1DDI_HRTDECODE) {
   log("create decoder %ux%u", c->Desc.SampleWidth, c->Desc.SampleHeight);
   if (!valid(&c->Desc) ||
       c->Config.ConfigBitstreamRaw != (codec(c->Desc.Guid) == AVC ? 2u : 1u) ||
       !IsEqualGUID(c->Config.guidConfigBitstreamEncryption, clear))
      return E_INVALIDARG;
   auto *p = (Session *)h.pDrvPrivate;
   *p = {};
   p->mode = codec(c->Desc.Guid);
   const UINT mask = p->mode == AVC ? 15 : 127;
   p->w = c->Desc.SampleWidth;
   p->h = c->Desc.SampleHeight;
   p->maxw = (p->w + mask) & ~mask;
   p->maxh = (p->h + mask) & ~mask;
   p->s = INVALID_SOCKET;
   return start(p) ? S_OK : E_FAIL;
}
static void APIENTRY destroy(Dev, HD h) {
   auto *p = (Session *)h.pDrvPrivate;
   log("destroy frames=%u", p->frames);
   LARGE_INTEGER freq;
   if (p->frames && QueryPerformanceFrequency(&freq)) {
      double us = 1000000.0 / freq.QuadPart / p->frames;
      log("mean_us roundtrip=%.1f upload=%.1f", p->waitTicks * us, p->uploadTicks * us);
   }
   p->mapping.release();
   free(p->staging);
   p->staging = nullptr;
   if (p->s != INVALID_SOCKET) {
      closesocket(p->s);
      WSACleanup();
      p->s = INVALID_SOCKET;
   }
}
static SIZE_T APIENTRY vs(Dev, const View *) { return sizeof(Output); }
static HRESULT APIENTRY view(Dev, const View *v, HV hv, D3D11_1DDI_HRTVIDEODECODEROUTPUTVIEW) {
   auto *r = CastResource(v->hDrvResource);
   log("view layer=%u count=%u", v->FirstArraySlice, v->ArraySize);
   if (!r || !r->resource || !r->nv12_uv ||
       !supports(v->DecodeProfile, r->resource->format == PIPE_FORMAT_R16_UNORM
                                       ? DXGI_FORMAT_P010
                                       : DXGI_FORMAT_NV12) ||
       v->MipSlice || v->FirstArraySlice >= r->resource->array_size || v->ArraySize > 1)
      return E_INVALIDARG;
   *(Output *)hv.pDrvPrivate = {r, v->FirstArraySlice, codec(v->DecodeProfile)};
   return S_OK;
}
static void APIENTRY unview(Dev, HV) {}
static HRESULT APIENTRY begin(Dev, HD h, const D3D11_1DDIARG_VIDEODECODERBEGINFRAME *b) {
   auto *p = (Session *)h.pDrvPrivate;
   auto *out = (Output *)b->hOutputView.pDrvPrivate;
   if (!out || b->ContentKeySize || p->out)
      return E_INVALIDARG;
   auto *r = out->tex->resource;
   log("begin layer=%u %ux%u", out->layer, r->width0, r->height0);
   if (out->mode != p->mode || r->width0 < p->w || r->height0 < p->h || r->width0 > p->maxw ||
       r->height0 > p->maxh)
      return E_INVALIDARG;
   p->w = p->maxw = r->width0;
   p->h = p->maxh = r->height0;
   p->out = out;
   p->submitted = false;
   return S_OK;
}
static void APIENTRY end(Dev, HD h) {
   auto *p = (Session *)h.pDrvPrivate;
   p->out = nullptr;
}
static HRESULT APIENTRY ext(Dev, HD, const D3D11_1DDIARG_VIDEODECODEREXTENSION *) {
   return E_NOTIMPL;
}
static HRESULT APIENTRY handle(Dev, HD, HANDLE *h) {
   *h = nullptr;
   return E_NOTIMPL;
}
static bool io(SOCKET s, void *data, UINT n, bool tx) {
   char *p = (char *)data;
   while (n) {
      int k = tx ? send(s, p, n, 0) : recv(s, p, n, 0);
      if (k <= 0)
         return false;
      p += k;
      n -= k;
   }
   return true;
}
static bool bind_private(SOCKET fd) {
   // Restrict all traffic to the dedicated APIPA interface. Do not fall back
   // to another adapter if the guest was configured without the private TAP.
   static const BYTE mac[] = {2, 0, 0, 0, 0x42, 0x42};
   ULONG n = 0;
   if (GetAdaptersAddresses(AF_INET, 0, nullptr, nullptr, &n) != ERROR_BUFFER_OVERFLOW || !n ||
       n > (1u << 20))
      return false;
   auto *head = (IP_ADAPTER_ADDRESSES *)malloc(n);
   if (!head)
      return false;
   bool ok = false;
   if (!GetAdaptersAddresses(AF_INET, 0, nullptr, head, &n)) {
      for (auto *p = head; p && !ok; p = p->Next) {
         if (p->PhysicalAddressLength != 6 || memcmp(p->PhysicalAddress, mac, 6) ||
             p->OperStatus != IfOperStatusUp)
            continue;
         DWORD idx = htonl(p->IfIndex);
         if (setsockopt(fd, IPPROTO_IP, IP_UNICAST_IF, (char *)&idx, sizeof idx))
            break;
         for (auto *a = p->FirstUnicastAddress; a && !ok; a = a->Next) {
            auto *addr = (sockaddr_in *)a->Address.lpSockaddr;
            if (addr && addr->sin_family == AF_INET &&
                (ntohl(addr->sin_addr.s_addr) >> 16) == 0xa9fe)
               ok = !bind(fd, (sockaddr *)addr, sizeof *addr);
         }
      }
   }
   free(head);
   return ok;
}
static bool connect_private(SOCKET fd, sockaddr_in &a) {
   u_long nonblock = 1;
   if (!bind_private(fd) || ioctlsocket(fd, FIONBIO, &nonblock))
      return false;
   if (connect(fd, (sockaddr *)&a, sizeof a)) {
      if (WSAGetLastError() != WSAEWOULDBLOCK)
         return false;
      fd_set wr, err;
      FD_ZERO(&wr);
      FD_SET(fd, &wr);
      err = wr;
      timeval timeout = {1, 0};
      if (select(0, nullptr, &wr, &err, &timeout) <= 0 || FD_ISSET(fd, &err))
         return false;
   }
   nonblock = 0;
   return !ioctlsocket(fd, FIONBIO, &nonblock);
}
static bool start(Session *p) {
   if (p->s != INVALID_SOCKET)
      return true;
   WSADATA data;
   if (WSAStartup(MAKEWORD(2, 2), &data))
      return false;
   SOCKET fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
   if (fd == INVALID_SOCKET) {
      WSACleanup();
      return false;
   }
   DWORD timeout = 5000;
   setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof timeout);
   setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (char *)&timeout, sizeof timeout);
   int one = 1;
   setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (char *)&one, 4);
   sockaddr_in a = {};
   a.sin_family = AF_INET;
   a.sin_port = htons(49162);
   a.sin_addr.s_addr = inet_addr("169.254.42.1");
   if (!connect_private(fd, a)) {
      log("private video endpoint unavailable");
      closesocket(fd);
      WSACleanup();
      return false;
   }
   UINT hello = 0;
   if (!io(fd, &hello, 4, false) || hello != 0x31435641) {
      closesocket(fd);
      WSACleanup();
      return false;
   }
   if (yttrium_gdi_debug_get_bool_option("D3D10UMD_YTTRIUM_IVSHMEM", false)) {
      bool mapped = p->mapping.open();
      log("ivshmem mapped=%u", (unsigned)mapped);
   }
   p->s = fd;
   return true;
}
// Keep only compressed data in private staging unless TCP frames are received.
static bool reserveStaging(Session *p, UINT required) {
   if (required > p->capacity) {
      auto *tmp = (uint8_t *)realloc(p->staging, required);
      if (!tmp)
         return false;
      p->staging = tmp;
      p->capacity = required;
   }
   return true;
}
// The host owns the slot until disconnect. There is only one outstanding
// submission: the next request is sent after both texture_subdata calls.
static bool receive(Session *p, UINT &result, UINT bytes, uint8_t *&mem) {
   if (!io(p->s, &result, 4, false))
      return false;
   if (!p->frames && p->mapping.base && result >= pgs::offer && result < pgs::offer + pgs::slots) {
      UINT index = result - pgs::offer;
      uint8_t *slot = p->mapping.base + index * pgs::stride;
      uint64_t cookie = 0;
      if (!io(p->s, &cookie, sizeof cookie, false))
         return false;
      UINT accept = cookie && cookie == __atomic_load_n((uint64_t *)slot, __ATOMIC_ACQUIRE);
      if (!io(p->s, &accept, 4, true) || !io(p->s, &result, 4, false))
         return false;
      if (accept)
         p->slot = slot;
      log("ivshmem slot=%u accepted=%u", index, accept);
   }
   if (!p->slot) {
      if (!p->frames)
         p->mapping.release();
      if (result != bytes || !reserveStaging(p, bytes))
         return false;
      mem = p->staging;
      return io(p->s, mem, bytes, false);
   }
   if (bytes > pgs::stride - pgs::offset || result != (pgs::request | bytes) ||
       __atomic_load_n((UINT *)(p->slot + 8), __ATOMIC_ACQUIRE) != p->frames + 1)
      return false;
   result = bytes;
   mem = p->slot + pgs::offset;
   return true;
}
static HRESULT APIENTRY submit(Dev dev, HD h, UINT n, const Buf *b) {
   auto *p = (Session *)h.pDrvPrivate;
   log("submit n=%u", n);
   if (!b || (n != 4 && !(p->mode != AVC && n == 3)) || !p->out || p->submitted)
      return E_INVALIDARG;
   struct pipe_context *pipe = CastPipeContext(dev);
   const Buf *ordered[4] = {};
   UINT total = 0;
   UINT header[8] = {p->mode, p->w, p->h, p->out->layer};
   for (UINT i = 0; i < n; i++) {
      unsigned j = 0;
      while (j < 4 && buffers[j].Type != b[i].BufferType)
         ++j;
      log("type=%d offset=%u size=%u", b[i].BufferType, b[i].DataOffset, b[i].DataSize);
      if (j >= 4 || ordered[j] || !b[i].DataSize || b[i].DataSize > buffers[j].Size ||
          b[i].IVSize || b[i].PartialEncryption)
         return E_INVALIDARG;
      auto *r = CastResource(b[i].hResource);
      if (!r || !r->buffer || !r->resource || b[i].DataOffset > r->resource->width0 ||
          b[i].DataSize > r->resource->width0 - b[i].DataOffset)
         return E_INVALIDARG;
      ordered[j] = b + i;
      total += b[i].DataSize;
      header[4 + j] = b[i].DataSize;
   }
   if (!header[6] || !header[7] || header[6] % 10 ||
       (p->mode == AVC
            ? header[4] != sizeof(DXVA_PicParams_H264) || header[5] != sizeof(DXVA_Qmatrix_H264)
            : header[4] != sizeof(DXVA_PicParams_HEVC) ||
                  (header[5] && header[5] != sizeof(DXVA_Qmatrix_HEVC))))
      return E_INVALIDARG;
   UINT pitch = p->w * (p->mode == HEVC10 ? 2 : 1);
   UINT bytes = pitch * p->h * 3 / 2;
   if (!reserveStaging(p, total))
      return E_OUTOFMEMORY;
   auto *mem = p->staging;
   uint8_t *q = mem;
   for (auto *desc : ordered) {
      if (!desc)
         continue;
      struct pipe_transfer *tx = nullptr;
      pipe_box box;
      u_box_1d(desc->DataOffset, desc->DataSize, &box);
      void *src = pipe->buffer_map(pipe, CastResource(desc->hResource)->resource, 0,
                                   PIPE_MAP_READ, &box, &tx);
      if (!src) {
         return E_FAIL;
      }
      memcpy(q, src, desc->DataSize);
      q += desc->DataSize;
      pipe_buffer_unmap(pipe, tx);
   }
   LARGE_INTEGER t0, t1, t2;
   QueryPerformanceCounter(&t0);
   UINT result = 0;
   if (!p->frames && p->mapping.base)
      header[3] |= pgs::request;
   bool ok = p->s != INVALID_SOCKET && io(p->s, header, sizeof header, true) &&
             io(p->s, mem, total, true) && receive(p, result, bytes, mem);
   QueryPerformanceCounter(&t1);
   if (ok) {
      auto *tex = p->out->tex;
      pipe_box box;
      u_box_2d(0, 0, p->w, p->h, &box);
      box.z = p->out->layer;
      pipe->texture_subdata(pipe, tex->resource, 0, 0, &box, mem, pitch, pitch * p->h);
      box.width /= 2;
      box.height /= 2;
      pipe->texture_subdata(pipe, tex->nv12_uv, 0, 0, &box, mem + pitch * p->h, pitch,
                            pitch * p->h / 2);
      QueryPerformanceCounter(&t2);
      p->waitTicks += t1.QuadPart - t0.QuadPart;
      p->uploadTicks += t2.QuadPart - t1.QuadPart;
      p->frames++;
      p->submitted = true;
   }
   log("rx %u ok=%u", result, (unsigned)ok);
   if (!ok && p->s != INVALID_SOCKET) {
      closesocket(p->s);
      WSACleanup();
      p->s = INVALID_SOCKET;
   }
   return ok ? S_OK : E_FAIL;
}
static SIZE_T APIENTRY ps(Dev, const D3D11_1DDIARG_CREATEVIDEOPROCESSORENUM *) { return 8; }
// D3D11 clients can query processor formats even for decode-only playback.
// No processor or rate-conversion mode is offered.
using HEnum = D3D11_1DDI_HVIDEOPROCESSORENUM;
static HRESULT APIENTRY pc(Dev, const D3D11_1DDIARG_CREATEVIDEOPROCESSORENUM *, HEnum,
                           D3D11_1DDI_HRTVIDEOPROCESSORENUM) {
   log("processor enumeration");
   return S_OK;
}
static void APIENTRY pd(Dev, HEnum) {}
static void APIENTRY processorFormat(Dev, HEnum, DXGI_FORMAT, UINT *caps) { *caps = 0; }
static void APIENTRY processorCaps(Dev, HEnum, D3D11_1DDI_VIDEO_PROCESSOR_CAPS *caps) {
   *caps = {};
}
static void APIENTRY rates(Dev, HEnum, UINT, D3D11_1DDI_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS *c) {
   *c = {};
}
static void APIENTRY customRate(Dev, HEnum, UINT, UINT,
                                D3D11_1DDI_VIDEO_PROCESSOR_CUSTOM_RATE *r) {
   *r = {};
}
static void APIENTRY filters(Dev, HEnum, D3D11_1DDI_VIDEO_PROCESSOR_FILTER,
                             D3D11_1DDI_VIDEO_PROCESSOR_FILTER_RANGE *r) {
   *r = {};
}
// Unexpected creation requests must fail cleanly, including when a caller
// assumes the first rate conversion mode exists without checking the count.
template <typename DescT> static SIZE_T APIENTRY unusedSize(Dev, const DescT *) { return 8; }
template <typename DescT, typename Object, typename Handle>
static HRESULT APIENTRY unavailable(Dev, const DescT *, Object, Handle) {
   return E_INVALIDARG;
}
template <typename Object> static void APIENTRY unusedDestroy(Dev, Object) {}
static HRESULT APIENTRY unsupportedCaps(Dev, const GUID *, const GUID *,
                                        D3D11_1DDI_VIDEO_CONTENT_PROTECTION_CAPS *caps) {
   if (caps)
      *caps = {};
   return E_NOTIMPL;
}
static HRESULT APIENTRY unsupportedKey(Dev, const GUID *, const GUID *, UINT, GUID *) {
   return E_NOTIMPL;
}
static HRESULT APIENTRY retrieve(Dev, UINT id, SIZE_T inSize, void *in, SIZE_T outSize,
                                 void *out) {
   log("retrieve id=%u in=%u out=%u", id, (UINT)inSize, (UINT)outSize);
   if (id != D3D11_1DDI_VIDEO_FUNCTIONS || !in || inSize < sizeof(D3D11_1DDI_VIDEO_INPUT))
      return E_NOTIMPL;
   auto *f = ((D3D11_1DDI_VIDEO_INPUT *)in)->p11VideoDeviceFuncs;
   if (!f)
      return E_INVALIDARG;
   if (outSize && out)
      memset(out, 0, outSize);
   *f = {};
   f->pfnGetContentProtectionCaps = unsupportedCaps;
   f->pfnGetCryptoKeyExchangeType = unsupportedKey;
   f->pfnGetVideoDecoderProfileCount = profiles;
   f->pfnGetVideoDecoderProfile = profile;
   f->pfnCheckVideoDecoderFormat = check;
   f->pfnGetVideoDecoderConfigCount = configs;
   f->pfnGetVideoDecoderConfig = config;
   f->pfnGetVideoDecoderBufferTypeCount = types;
   f->pfnGetVideoDecoderBufferInfo = info;
   f->pfnCalcPrivateVideoDecoderSize = size;
   f->pfnCreateVideoDecoder = create;
   f->pfnDestroyVideoDecoder = destroy;
   f->pfnVideoDecoderExtension = ext;
   f->pfnVideoDecoderGetHandle = handle;
   f->pfnVideoDecoderBeginFrame = begin;
   f->pfnVideoDecoderEndFrame = end;
   f->pfnVideoDecoderSubmitBuffers = submit;
   f->pfnCalcPrivateVideoDecoderOutputViewSize = vs;
   f->pfnCreateVideoDecoderOutputView = view;
   f->pfnDestroyVideoDecoderOutputView = unview;
   f->pfnCalcPrivateVideoProcessorEnumSize = ps;
   f->pfnCreateVideoProcessorEnum = pc;
   f->pfnDestroyVideoProcessorEnum = pd;
   f->pfnCheckVideoProcessorFormat = processorFormat;
   f->pfnGetVideoProcessorCaps = processorCaps;
   f->pfnGetVideoProcessorRateConversionCaps = rates;
   f->pfnGetVideoProcessorCustomRate = customRate;
   f->pfnCalcPrivateVideoProcessorSize = unusedSize;
   f->pfnCreateVideoProcessor = unavailable;
   f->pfnDestroyVideoProcessor = unusedDestroy;
   f->pfnCalcPrivateVideoProcessorInputViewSize = unusedSize;
   f->pfnCreateVideoProcessorInputView = unavailable;
   f->pfnDestroyVideoProcessorInputView = unusedDestroy;
   f->pfnCalcPrivateVideoProcessorOutputViewSize = unusedSize;
   f->pfnCreateVideoProcessorOutputView = unavailable;
   f->pfnDestroyVideoProcessorOutputView = unusedDestroy;
   f->pfnGetVideoProcessorFilterRange = filters;
   return S_OK;
}
} // namespace n6
