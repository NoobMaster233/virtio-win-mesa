// Experimental H.264 VLD, D3D11.1 video DDI (x64).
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
static const GUID clear = {
    0x1b81bed0, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
static bool enabled() {
   return yttrium_gdi_debug_get_bool_option("D3D10UMD_YTTRIUM_AVC", false) &&
          yttrium_gdi_debug_get_bool_option("D3D10UMD_YTTRIUM_NV12", false);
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
};
struct Session {
   UINT w, h;
   Output *out;
   SOCKET s;
   unsigned frames;
   bool submitted;
};
static bool valid(const Desc *d) {
   return d && IsEqualGUID(d->Guid, avc) && d->OutputFormat == DXGI_FORMAT_NV12 &&
          d->SampleWidth >= 32 && d->SampleWidth <= 1920 && d->SampleHeight >= 32 &&
          d->SampleHeight <= 1088;
}
static void APIENTRY profiles(Dev, UINT *n) {
   *n = 1;
   log("profiles");
}
static void APIENTRY profile(Dev, UINT i, GUID *v) { *v = i ? GUID{} : avc; }
static void APIENTRY check(Dev, const GUID *g, DXGI_FORMAT f, BOOL *ok) {
   *ok = g && IsEqualGUID(*g, avc) && f == DXGI_FORMAT_NV12;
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
   c->ConfigBitstreamRaw = 2;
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
   if (!valid(&c->Desc) || c->Config.ConfigBitstreamRaw != 2 ||
       !IsEqualGUID(c->Config.guidConfigBitstreamEncryption, clear))
      return E_INVALIDARG;
   auto *p = (Session *)h.pDrvPrivate;
   *p = {};
   p->w = (c->Desc.SampleWidth + 15) & ~15u;
   p->h = (c->Desc.SampleHeight + 15) & ~15u;
   p->s = INVALID_SOCKET;
   return start(p) ? S_OK : E_FAIL;
}
static void APIENTRY destroy(Dev, HD h) {
   auto *p = (Session *)h.pDrvPrivate;
   log("destroy frames=%u", p->frames);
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
   if (!r || !r->resource || !r->nv12_uv || !IsEqualGUID(v->DecodeProfile, avc) || v->MipSlice ||
       v->FirstArraySlice >= r->resource->array_size || v->ArraySize > 1)
      return E_INVALIDARG;
   *(Output *)hv.pDrvPrivate = {r, v->FirstArraySlice};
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
   if (r->width0 != p->w || r->height0 != p->h)
      return E_INVALIDARG;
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
      log("private AVC endpoint unavailable");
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
   p->s = fd;
   return true;
}
static HRESULT APIENTRY submit(Dev dev, HD h, UINT n, const Buf *b) {
   auto *p = (Session *)h.pDrvPrivate;
   log("submit n=%u", n);
   if (!b || n != 4 || !p->out || p->submitted)
      return E_INVALIDARG;
   struct pipe_context *pipe = CastPipeContext(dev);
   const Buf *ordered[4] = {};
   UINT total = 0;
   UINT header[8] = {0x31435641, p->w, p->h, p->out->layer};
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
   if (header[4] != sizeof(DXVA_PicParams_H264) || header[5] != sizeof(DXVA_Qmatrix_H264) ||
       header[6] % sizeof(DXVA_Slice_H264_Short))
      return E_INVALIDARG;
   UINT bytes = p->w * p->h * 3 / 2;
   auto *mem = (uint8_t *)malloc(MAX2(total, bytes));
   if (!mem)
      return E_OUTOFMEMORY;
   uint8_t *q = mem;
   for (auto *desc : ordered) {
      struct pipe_transfer *tx = nullptr;
      pipe_box box;
      u_box_1d(desc->DataOffset, desc->DataSize, &box);
      void *src = pipe->buffer_map(pipe, CastResource(desc->hResource)->resource, 0, PIPE_MAP_READ,
                                   &box, &tx);
      if (!src) {
         free(mem);
         return E_FAIL;
      }
      memcpy(q, src, desc->DataSize);
      q += desc->DataSize;
      pipe_buffer_unmap(pipe, tx);
   }
   UINT result = 0;
   bool ok = p->s != INVALID_SOCKET && io(p->s, header, sizeof header, true) &&
             io(p->s, mem, total, true) && io(p->s, &result, 4, false) && result == bytes &&
             io(p->s, mem, bytes, false);
   if (ok) {
      auto *tex = p->out->tex;
      pipe_box box;
      u_box_2d(0, 0, p->w, p->h, &box);
      box.z = p->out->layer;
      pipe->texture_subdata(pipe, tex->resource, 0, 0, &box, mem, p->w, p->w * p->h);
      box.width /= 2;
      box.height /= 2;
      pipe->texture_subdata(pipe, tex->nv12_uv, 0, 0, &box, mem + p->w * p->h, p->w,
                            p->w * p->h / 2);
      p->frames++;
      p->submitted = true;
   }
   log("rx %u ok=%u", result, (unsigned)ok);
   free(mem);
   if (!ok && p->s != INVALID_SOCKET) {
      closesocket(p->s);
      WSACleanup();
      p->s = INVALID_SOCKET;
   }
   return ok ? S_OK : E_FAIL;
}
static SIZE_T APIENTRY ps(Dev, const D3D11_1DDIARG_CREATEVIDEOPROCESSORENUM *) { return 8; }
static HRESULT APIENTRY pc(Dev, const D3D11_1DDIARG_CREATEVIDEOPROCESSORENUM *,
                           D3D11_1DDI_HVIDEOPROCESSORENUM, D3D11_1DDI_HRTVIDEOPROCESSORENUM) {
   return E_NOTIMPL;
}
static void APIENTRY pd(Dev, D3D11_1DDI_HVIDEOPROCESSORENUM) {}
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
   return S_OK;
}
} // namespace n6
