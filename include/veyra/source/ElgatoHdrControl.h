#pragma once
#include "veyra/pipeline/FramePacket.h"
#include <dshow.h>
#include <wrl/client.h>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

struct IKsControl;
namespace veyra::source {
struct ElgatoHdrPacket {
    bool valid=false;
    unsigned eotf=0;
    float peak=0, maxCll=0, maxFall=0;
};
bool isElgatoMk2(std::wstring_view name);
// Any Elgato capture filter: "Elgato ..." names and the "Game Capture ..." family.
bool isElgatoDevice(std::wstring_view name);
ElgatoHdrPacket parseElgatoHdrPacket(const std::array<unsigned char,32>& bytes);
// Elgato 4K X: reads the source HDR InfoFrame from the card's UVC extension
// unit command mailbox (topology node `node`). False leaves `packet` untouched.
bool readElgato4kxHdrPacket(IKsControl* control,ULONG node,std::array<unsigned char,32>& packet);

// Elgato USB cards (HD60 S+, HD60 X) have neither the PCIe driver property set
// nor the 4K X extension unit: their HDR InfoFrame and hardware tonemapper sit
// behind a HID -> I2C bridge to the card MCU (elgatosf/capture-device-support).
struct ElgatoUsbModel {
    uint16_t productId=0;
    bool newChipset=false; // HD60 X and later; the HD60 S+ uses the original HID reports
};
// Identifies a supported Elgato USB card from its DirectShow device path
// (USB VID_0FD9 with a known PID). Other paths, including other Elgato
// products that have their own control paths, return nullopt.
std::optional<ElgatoUsbModel> elgatoUsbModel(std::wstring_view devicePath);
// Raw HID report I/O. report[0] is the report ID; the caller sizes the buffer.
class ElgatoHidTransport {
public:
    virtual ~ElgatoHidTransport()=default;
    virtual bool setOutputReport(std::vector<unsigned char>& report)=0;
    virtual bool getInputReport(std::vector<unsigned char>& report)=0;
    virtual size_t outputReportBytes()const=0;
    virtual size_t inputReportBytes()const=0;
};
// Opens the HID interface that belongs to the same USB card as the video path.
std::unique_ptr<ElgatoHidTransport> openElgatoHid(std::wstring_view videoDevicePath,const ElgatoUsbModel& model);
bool setElgatoUsbTonemap(ElgatoHidTransport& hid,bool newChipset,bool enable);
// Reads the source HDR InfoFrame into the standard 32-byte packet layout used
// by parseElgatoHdrPacket. False leaves `packet` untouched.
bool readElgatoUsbHdrPacket(ElgatoHidTransport& hid,bool newChipset,std::array<unsigned char,32>& packet);

// Session-scoped device control; release it after Stop and before the filter.
class ElgatoHdrControl {
public:
    ~ElgatoHdrControl();
    ElgatoHdrControl()=default;
    ElgatoHdrControl(const ElgatoHdrControl&)=delete;
    ElgatoHdrControl& operator=(const ElgatoHdrControl&)=delete;
    // p010=true for the 10-bit HDR format, false for 8-bit formats (NV12, YUY2, RGB).
    // devicePath selects the USB HID control for HD60 S+/HD60 X; `hid`
    // overrides the transport (tests). Neither is needed for other cards.
    bool configure(IUnknown* filter,std::wstring_view name,bool p010,
                   unsigned overrideValue,pipeline::ColorDescription& color,
                   std::wstring_view devicePath={},ElgatoHidTransport* hid=nullptr);
private:
    // strict: a failed or contradicted write fails the connection (MK.2 P010).
    bool setTonemap(DWORD desired,bool strict);
    bool configureImpl(IUnknown* filter,std::wstring_view name,bool p010,
                       unsigned overrideValue,pipeline::ColorDescription& color);
    Microsoft::WRL::ComPtr<IKsPropertySet> properties_;
    // USB HID control, held only for the duration of configure().
    ElgatoHidTransport* hid_=nullptr;
    bool hidNewChipset_=false;
    DWORD original_=0;
    bool restore_=false;
};
}
