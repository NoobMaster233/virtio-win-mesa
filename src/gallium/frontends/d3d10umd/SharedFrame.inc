// Optional x64 guest mapping for a single dedicated ivshmem-plain device.
// Device ABI: virtio-win/kvm-guest-drivers-windows, ivshmem/Public.h.
#include <setupapi.h>
#include <winioctl.h>
namespace pgs {
constexpr unsigned slots = 4, stride = 32u << 20, offset = 4096;
constexpr unsigned request = 0x80000000u, offer = 0x50475300u;
struct DeviceMapping {
   HANDLE file;
   uint8_t *base;

   void release() {
      if (file) {
         DWORD bytes;
         DeviceIoControl(file, CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS),
                         nullptr, 0, nullptr, 0, &bytes, nullptr);
         CloseHandle(file);
         file = nullptr;
         base = nullptr;
      }
   }

   bool open() {
      const GUID guid = {
          0xdf576976, 0x569d, 0x4672, {0x95, 0xa0, 0xf5, 0x7e, 0x4e, 0xa0, 0xb2, 0x10}};
      HDEVINFO set = SetupDiGetClassDevsA(&guid, nullptr, nullptr,
                                          DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
      if (set == INVALID_HANDLE_VALUE)
         return false;
      SP_DEVICE_INTERFACE_DATA iface = {}, other = {};
      iface.cbSize = other.cbSize = sizeof iface;
      alignas(SP_DEVICE_INTERFACE_DETAIL_DATA_A) char storage[1024] = {};
      auto *detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_A *>(storage);
      detail->cbSize = sizeof *detail;
      bool ok = SetupDiEnumDeviceInterfaces(set, nullptr, &guid, 0, &iface) &&
                !SetupDiEnumDeviceInterfaces(set, nullptr, &guid, 1, &other) &&
                GetLastError() == ERROR_NO_MORE_ITEMS &&
                SetupDiGetDeviceInterfaceDetailA(set, &iface, detail, sizeof storage, nullptr,
                                                 nullptr);
      SetupDiDestroyDeviceInfoList(set);
      if (!ok)
         return false;
      HANDLE f = CreateFileA(detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
      if (f == INVALID_HANDLE_VALUE)
         return false;
      struct Region {
         UINT16 peer;
         UINT64 size;
         PVOID ptr;
         UINT16 vectors;
      } region = {};
      static_assert(sizeof(Region) == 32 && offsetof(Region, ptr) == 16);
      UINT8 cached = 1;
      DWORD bytes = 0;
      if (!DeviceIoControl(f, CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS),
                           &cached, sizeof cached, &region, sizeof region, &bytes, nullptr)) {
         CloseHandle(f);
         return false;
      }
      file = f;
      if (bytes != sizeof region || !region.ptr || region.size != slots * stride) {
         release();
         return false;
      }
      base = static_cast<uint8_t *>(region.ptr);
      return true;
   }
};
// Some IVSHMEM driver builds reject a second mapping in the same process.
// Keep one cached view only while this UMD has active decoder sessions.
// Workers still allocate and lock distinct slots for these sessions.
static SRWLOCK mappingLock = SRWLOCK_INIT;
static DeviceMapping device = {};
static unsigned users = 0;
struct Mapping {
   uint8_t *base;

   bool open() {
      AcquireSRWLockExclusive(&mappingLock);
      if (users || device.open()) {
         ++users;
         base = device.base;
      }
      ReleaseSRWLockExclusive(&mappingLock);
      return base != nullptr;
   }

   void release() {
      if (!base)
         return;
      AcquireSRWLockExclusive(&mappingLock);
      base = nullptr;
      if (!--users)
         device.release();
      ReleaseSRWLockExclusive(&mappingLock);
   }
};
} // namespace pgs
