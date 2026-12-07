// Adapted from elgatosf/capture-device-support (MIT, Corsair Memory, Inc. 2022)
// and Nitlink (MIT, NitLink Contributors 2026). Pins and changes: THIRD_PARTY_NOTICES.md.
#include "veyra/source/ElgatoHdrControl.h"
#include "veyra/source/CaptureColorOverride.h"
#include "veyra/Log.h"
#include <ks.h>
#include <ksmedia.h>
#include <ksproxy.h>
#include <vidcap.h>
#include <cfgmgr32.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <algorithm>
#include <format>
#include <numeric>
#include <string>
#include <vector>

namespace veyra::source {
namespace {
constexpr GUID propertySet{0xD1E5209F,0x68FD,0x4529,{0xBE,0xE0,0x5E,0x7A,0x1F,0x47,0x92,0x26}};
constexpr DWORD packetLow=720,packetHigh=721,tonemap=722;
std::string narrowForLog(std::wstring_view value) {
    const int size=value.empty()?0:WideCharToMultiByte(CP_UTF8,0,value.data(),int(value.size()),nullptr,0,nullptr,nullptr);
    std::string out(size_t(std::max(size,0)),'\0');
    if(size>0)WideCharToMultiByte(CP_UTF8,0,value.data(),int(value.size()),out.data(),size,nullptr,nullptr);
    return out;
}
void record(const char* op,DWORD id,HRESULT hr,DWORD size) {
    log::info("capture-elgato",std::format("{} property={} hr=0x{:08X} bytesOrFlags={}",op,id,uint32_t(hr),size));
}
HRESULT read(IKsPropertySet* ps,DWORD id,void* data,DWORD size) {
    DWORD returned=0;
    const HRESULT hr=ps->Get(propertySet,id,nullptr,0,data,size,&returned);
    record("Get",id,hr,returned);
    return FAILED(hr)?hr:returned==size?S_OK:HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
}
}
bool isElgatoMk2(std::wstring_view name) {
    for(const auto* alias:{L"Game Capture 4K60 Pro MK.2",L"Elgato Game Capture 4K60 Pro MK.2"})
        if(CompareStringOrdinal(name.data(),int(name.size()),alias,-1,TRUE)==CSTR_EQUAL)return true;
    return false;
}
bool isElgatoDevice(std::wstring_view name) {
    // Same identity rule as Nitlink plus the vendor's "Game Capture ..." filter
    // names (HD60 X/S+, 4K60 Pro/S+). Generic names never enter this path.
    std::wstring lower(name);
    std::transform(lower.begin(),lower.end(),lower.begin(),[](wchar_t c){return wchar_t(towlower(c));});
    return isElgatoMk2(name)||lower.find(L"elgato")!=std::wstring::npos||lower.rfind(L"game capture ",0)==0;
}
ElgatoHdrPacket parseElgatoHdrPacket(const std::array<unsigned char,32>& b) {
    // Unlike an absent/failed read, an all-zero packet is the driver's SDR report.
    if(std::all_of(b.begin(),b.end(),[](auto v){return v==0;}))return {true};
    if((b[0]&0x7f)!=7||b[1]!=1||b[2]!=26||b[5]!=0)return {};
    unsigned sum=0;for(unsigned i=0;i<30;++i)sum+=b[i];
    if((sum&255)!=0||(b[4]!=0&&b[4]!=2&&b[4]!=3))return {};
    const auto u16=[&](unsigned i){return float(unsigned(b[i])|(unsigned(b[i+1])<<8));};
    return {true,b[4],u16(22),u16(26),u16(28)};
}
bool readElgato4kxHdrPacket(IKsControl* control,ULONG node,std::array<unsigned char,32>& packet) {
    // Nitlink protocol: selector 2 carries a length, selector 1 the request or
    // reply; all bytes of a message sum to zero. Writes reach only this unit.
    constexpr GUID unit{0x961073C7,0x49F7,0x44F2,{0xAB,0x42,0xE9,0x40,0x40,0x59,0x40,0xC2}};
    const auto io=[&](ULONG selector,ULONG flag,void* data,ULONG size,ULONG* returned) {
        KSP_NODE p{};p.Property.Set=unit;p.Property.Id=selector;p.Property.Flags=flag|KSPROPERTY_TYPE_TOPOLOGY;p.NodeId=node;
        return control->KsProperty(&p.Property,sizeof(p),data,size,returned);
    };
    const auto round=[&](std::array<unsigned char,9> request,std::vector<unsigned char>& reply) {
        ULONG n=0;unsigned short length=static_cast<unsigned short>(request.size());
        // A card without this unit rejects the first write, so nothing else is sent.
        auto hr=io(2,KSPROPERTY_TYPE_SET,&length,sizeof(length),&n);
        if(FAILED(hr)){record("4K X XU length Set",2,hr,0);return false;}
        Sleep(3);
        hr=io(1,KSPROPERTY_TYPE_SET,request.data(),ULONG(request.size()),&n);
        if(FAILED(hr)){record("4K X XU request Set",1,hr,0);return false;}
        Sleep(3);
        length=0;
        for(int i=0;i<16&&!length;++i) {
            n=0;
            if(FAILED(io(2,KSPROPERTY_TYPE_GET,&length,sizeof(length),&n))||n<sizeof(length))length=0;
            if(!length)Sleep(4);
        }
        if(!length||length>256)return false;
        reply.assign(length,0);n=0;
        hr=io(1,KSPROPERTY_TYPE_GET,reply.data(),length,&n);
        reply.resize(SUCCEEDED(hr)?std::min<ULONG>(n,length):0);
        return !reply.empty();
    };
    std::vector<unsigned char> reply;
    // Readiness poll first, as the vendor application does; its reply is unused.
    if(!round({0xA0,0x06,0,0,0x67,0,0,0,0xF3},reply)||!round({0xA1,0x06,0,0,0x65,0,0,0,0xF4},reply))return false;
    const bool ok=reply.size()>=36&&reply[0]==0xA1&&reply[1]==0x22&&(std::accumulate(reply.begin(),reply.end(),0u)&255)==0;
    log::info("capture-elgato",std::format("4K X XU HDR reply bytes={} head={:02X}/{:02X} accepted={}",reply.size(),reply[0],reply.size()>1?reply[1]:0,ok));
    if(ok) {
        // The 4K X sends header then payload with no InfoFrame checksum byte (seen
        // on a PQ source: 87 01 1A 02 00...); the mailbox checksum covers it, so
        // restore the standard layout for parseElgatoHdrPacket.
        std::copy_n(reply.begin()+4,3,packet.begin());packet[3]=0;
        std::copy_n(reply.begin()+7,packet.size()-4,packet.begin()+4);
        packet[3]=static_cast<unsigned char>(0u-std::accumulate(packet.begin(),packet.begin()+30,0u));
    }
    return ok;
}
namespace {
// elgatosf/capture-device-support Library/ElgatoUVCDevice.cpp: I2C to the card
// MCU over HID. The HD60 S+ (original chipset) and HD60 X (new chipset) frame
// the same register access differently.
constexpr unsigned char mcuAddress=0x55,registerHdrPacket=0x09,registerTonemap=0x0A;
constexpr unsigned char originalReadSetId=9,originalReadGetId=10,originalWriteId=11;
constexpr unsigned char newReadId=5,newWriteId=6,newCaseWrite=6,newCaseRead=7;
// New chipset: the report case is coded into the requested input length.
constexpr size_t newChipsetReadBytes=0xFF|(size_t(newCaseRead)<<8);
constexpr unsigned char maxInfoFramePayload=27,drPayloadBytes=26;

bool hidWrite(ElgatoHidTransport& hid,unsigned char reportId,const std::vector<unsigned char>& message) {
    const size_t length=hid.outputReportBytes();
    if(length<2||message.size()>length-1)return false;
    std::vector<unsigned char> report(length,0);
    report[0]=reportId;
    std::copy(message.begin(),message.end(),report.begin()+1);
    return hid.setOutputReport(report);
}
bool i2cWrite(ElgatoHidTransport& hid,bool newChipset,unsigned char reg,unsigned char value) {
    if(newChipset) {
        constexpr unsigned char writeLength=2; // register + one data byte
        return hidWrite(hid,newWriteId,{static_cast<unsigned char>(4+writeLength),newCaseWrite,mcuAddress,writeLength,reg,value});
    }
    return hidWrite(hid,originalWriteId,{mcuAddress,reg,1,value});
}
// Returns the raw input report; the register data starts at report[1] on both chipsets.
bool i2cRead(ElgatoHidTransport& hid,bool newChipset,unsigned char reg,unsigned char length,std::vector<unsigned char>& report) {
    if(newChipset) {
        if(!hidWrite(hid,newWriteId,{6,newCaseRead,mcuAddress,1,reg,length}))return false;
        report.assign(newChipsetReadBytes,0);report[0]=newReadId;
    } else {
        if(!hidWrite(hid,originalReadSetId,{mcuAddress,reg,length}))return false;
        report.assign(hid.inputReportBytes(),0);
        if(report.empty())return false;
        report[0]=originalReadGetId;
    }
    return hid.getInputReport(report)&&report.size()>size_t(length);
}

std::wstring lowerCopy(std::wstring_view value) {
    std::wstring lower(value);
    std::transform(lower.begin(),lower.end(),lower.begin(),[](wchar_t c){return wchar_t(towlower(c));});
    return lower;
}
std::wstring deviceId(DEVINST node) {
    wchar_t buffer[MAX_DEVICE_ID_LEN]{};
    return CM_Get_Device_IDW(node,buffer,MAX_DEVICE_ID_LEN,0)==CR_SUCCESS?lowerCopy(buffer):std::wstring{};
}
// The USB device node of the whole card ("usb\vid_0fd9&pid_006a\<serial>"),
// parent of the composite interface the video function lives on.
std::wstring usbCardNode(DEVINST node) {
    for(int depth=0;depth<4&&node;++depth) {
        const auto id=deviceId(node);
        if(id.starts_with(L"usb\\vid_")&&id.find(L"&mi_")==std::wstring::npos)return id;
        DEVINST parent=0;
        if(CM_Get_Parent(&parent,node,0)!=CR_SUCCESS)break;
        node=parent;
    }
    return {};
}
std::wstring videoCardNode(std::wstring_view path) {
    if(path.starts_with(L"@device:pnp:"))path.remove_prefix(12);
    const auto end=path.find(L"#{");
    if(!path.starts_with(L"\\\\?\\")||end==std::wstring_view::npos)return {};
    std::wstring instance(path.substr(4,end-4));
    for(auto& c:instance)if(c==L'#')c=L'\\';
    DEVINST node=0;
    if(CM_Locate_DevNodeW(&node,instance.data(),CM_LOCATE_DEVNODE_NORMAL)!=CR_SUCCESS)return {};
    return usbCardNode(node);
}

class WindowsElgatoHid final:public ElgatoHidTransport {
public:
    WindowsElgatoHid(HANDLE handle,const HIDP_CAPS& caps):handle_(handle),caps_(caps){}
    ~WindowsElgatoHid()override{CloseHandle(handle_);}
    bool setOutputReport(std::vector<unsigned char>& report)override{
        return !report.empty()&&HidD_SetOutputReport(handle_,report.data(),ULONG(report.size()));
    }
    bool getInputReport(std::vector<unsigned char>& report)override{
        return !report.empty()&&HidD_GetInputReport(handle_,report.data(),ULONG(report.size()));
    }
    size_t outputReportBytes()const override{return caps_.OutputReportByteLength;}
    size_t inputReportBytes()const override{return caps_.InputReportByteLength;}
private:
    HANDLE handle_;
    HIDP_CAPS caps_;
};
}

std::optional<ElgatoUsbModel> elgatoUsbModel(std::wstring_view devicePath) {
    const auto lower=lowerCopy(devicePath);
    constexpr std::wstring_view tag=L"vid_0fd9&pid_";
    const auto at=lower.find(tag);
    if(at==std::wstring::npos||lower.size()<at+tag.size()+4)return std::nullopt;
    unsigned pid=0;
    for(size_t i=0;i<4;++i) {
        const wchar_t c=lower[at+tag.size()+i];
        const int digit=c>=L'0'&&c<=L'9'?c-L'0':c>=L'a'&&c<=L'f'?c-L'a'+10:-1;
        if(digit<0)return std::nullopt;
        pid=pid*16+unsigned(digit);
    }
    switch(pid) {
    case 0x006A:return ElgatoUsbModel{uint16_t(pid),false}; // HD60 S+
    case 0x0082:case 0x008A:return ElgatoUsbModel{uint16_t(pid),true}; // HD60 X, HD60 X Rev. 2
    default:return std::nullopt;
    }
}

std::unique_ptr<ElgatoHidTransport> openElgatoHid(std::wstring_view videoDevicePath,const ElgatoUsbModel& model) {
    const auto card=videoCardNode(videoDevicePath);
    GUID hidClass{};HidD_GetHidGuid(&hidClass);
    const HDEVINFO set=SetupDiGetClassDevsW(&hidClass,nullptr,nullptr,DIGCF_PRESENT|DIGCF_DEVICEINTERFACE);
    if(set==INVALID_HANDLE_VALUE)return nullptr;
    std::unique_ptr<ElgatoHidTransport> result;
    unsigned candidates=0;
    for(DWORD index=0;!result;++index) {
        SP_DEVICE_INTERFACE_DATA iface{sizeof(iface)};
        if(!SetupDiEnumDeviceInterfaces(set,nullptr,&hidClass,index,&iface))break;
        DWORD bytes=0;
        SetupDiGetDeviceInterfaceDetailW(set,&iface,nullptr,0,&bytes,nullptr);
        if(bytes<sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W))continue;
        std::vector<unsigned char> storage(bytes);
        auto* detail=reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(storage.data());
        detail->cbSize=sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        SP_DEVINFO_DATA info{sizeof(info)};
        if(!SetupDiGetDeviceInterfaceDetailW(set,&iface,detail,bytes,nullptr,&info))continue;
        // With several cards of one model, only the HID function of the
        // selected card may be addressed; an unresolved card takes the first.
        if(!card.empty()&&usbCardNode(info.DevInst)!=card)continue;
        const HANDLE handle=CreateFileW(detail->DevicePath,GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,0,nullptr);
        if(handle==INVALID_HANDLE_VALUE)continue;
        HIDD_ATTRIBUTES attributes{sizeof(attributes)};
        HIDP_CAPS caps{};PHIDP_PREPARSED_DATA parsed=nullptr;
        bool usable=HidD_GetAttributes(handle,&attributes)&&attributes.VendorID==0x0FD9&&attributes.ProductID==model.productId;
        if(usable&&HidD_GetPreparsedData(handle,&parsed)) {
            usable=HidP_GetCaps(parsed,&caps)==HIDP_STATUS_SUCCESS&&caps.OutputReportByteLength>1&&caps.InputReportByteLength>1;
            HidD_FreePreparsedData(parsed);
        } else usable=false;
        if(!usable){CloseHandle(handle);continue;}
        ++candidates;
        result=std::make_unique<WindowsElgatoHid>(handle,caps);
    }
    SetupDiDestroyDeviceInfoList(set);
    log::info("capture-elgato",std::format("USB HID pid=0x{:04X} newChipset={} cardResolved={} opened={}",model.productId,model.newChipset,!card.empty(),bool(result)));
    return result;
}

bool setElgatoUsbTonemap(ElgatoHidTransport& hid,bool newChipset,bool enable) {
    return i2cWrite(hid,newChipset,registerTonemap,enable?1:0);
}

bool readElgatoUsbHdrPacket(ElgatoHidTransport& hid,bool newChipset,std::array<unsigned char,32>& packet) {
    // Vendor code asks the HD60 S+ for 33 bytes and the new chipset for 32; the
    // InfoFrame starts after the report ID byte in both replies.
    std::vector<unsigned char> report;
    if(!i2cRead(hid,newChipset,registerHdrPacket,newChipset?32:33,report)||report.size()<1+packet.size())return false;
    std::array<unsigned char,32> bytes{};
    std::copy_n(report.begin()+1,bytes.size(),bytes.begin());
    // Firmware quirk (HD60 S+, early HD60 X): the DR InfoFrame reports an
    // invalid payload length whose checksum includes the wrong length byte.
    if((bytes[0]&0x7f)==7&&bytes[2]>maxInfoFramePayload) {
        const unsigned char diff=static_cast<unsigned char>(bytes[2]-drPayloadBytes);
        bytes[2]=drPayloadBytes;
        bytes[3]=static_cast<unsigned char>(bytes[3]+diff);
    }
    packet=bytes;
    return true;
}

bool ElgatoHdrControl::setTonemap(DWORD desired,bool strict) {
    if(properties_) {
        const bool originalKnown=SUCCEEDED(read(properties_.Get(),tonemap,&original_,sizeof(original_)))&&original_<=1;
        if(originalKnown&&original_==desired)return true;
        DWORD flags=0;auto hr=properties_->QuerySupported(propertySet,tonemap,&flags);
        record("QuerySupported",tonemap,hr,flags);
        // Official SDK issues Set directly. QuerySupported is advisory because
        // installed MK.2 drivers need not advertise every private property.
        DWORD value=desired;
        hr=properties_->Set(propertySet,tonemap,nullptr,0,&value,sizeof(value));
        record("Set",tonemap,hr,sizeof(value));
        if(SUCCEEDED(hr)) {
            restore_=originalKnown;
            DWORD actual=0;
            const auto readback=read(properties_.Get(),tonemap,&actual,sizeof(actual));
            if(SUCCEEDED(readback)&&actual!=desired) {
                log::error("capture-elgato","Tonemap readback disagrees; refusing a mislabeled color contract");
                return !strict;
            }
            if(!originalKnown)log::warn("capture-elgato","Tonemap original state unreadable; Set succeeded but close cannot restore an unknown value");
            return true;
        }
        // Cards without the vendor set (4K X/4K S answer E_PROP_SET_UNSUPPORTED)
        // keep their own state; only the MK.2 HDR contract depends on it.
        if(!hid_&&!strict)log::info("capture-elgato",std::format("hardware tonemap control not available on this card (hr=0x{:08X}); card state unchanged",uint32_t(hr)));
    }
    if(hid_) {
        // USB cards: the MCU register is write-only in the vendor protocol, so
        // the original state is unknown and is not restored on close (OBS parity).
        const bool ok=setElgatoUsbTonemap(*hid_,hidNewChipset_,desired!=0);
        log::info("capture-elgato",std::format("USB HID tonemap={} newChipset={} ok={}",desired,hidNewChipset_,ok));
        return ok||!strict;
    }
    return !strict;
}
bool ElgatoHdrControl::configure(IUnknown* filter,std::wstring_view name,bool p010,
                                unsigned overrideValue,pipeline::ColorDescription& color,
                                std::wstring_view devicePath,ElgatoHidTransport* hid) {
    const auto usb=elgatoUsbModel(devicePath);
    if(!filter||!(isElgatoDevice(name)||usb))return true;
    std::unique_ptr<ElgatoHidTransport> owned;
    if(usb&&!isElgatoMk2(name)) {
        if(!hid){owned=openElgatoHid(devicePath,*usb);hid=owned.get();}
        hid_=hid;hidNewChipset_=usb->newChipset;
    }
    const bool ok=configureImpl(filter,name,p010,overrideValue,color);
    // Release the HID handle now: the card keeps the register value, and the
    // vendor utility may need the interface while Veyra is capturing.
    hid_=nullptr;
    return ok;
}
bool ElgatoHdrControl::configureImpl(IUnknown* filter,std::wstring_view name,bool p010,
                                    unsigned overrideValue,pipeline::ColorDescription& color) {
    if(!validCaptureColorOverride(overrideValue))return false;
    const bool mk2=isElgatoMk2(name);
    const unsigned space=captureColorSpace(overrideValue);
    // Nitlink: Elgato cards other than the MK.2 send HDR P010 with limited luma
    // and full-range chroma (MK.2 uses standard 64..960 chroma). An explicit
    // range choice by the user stays authoritative.
    if(p010&&!mk2&&!captureColorRange(overrideValue)&&color.range!=pipeline::ColorRange::Full) {
        color.fullRangeChroma=true;
        log::info("capture-elgato",std::format("non-MK.2 Elgato P010: limited luma, full-range chroma (Nitlink policy) device={}",narrowForLog(name)));
    }
    auto hr=filter->QueryInterface(IID_PPV_ARGS(&properties_));
    record("QueryInterface",0,hr,0);
    if(FAILED(hr)&&!hid_) {
        log::warn("capture-elgato","Elgato private control unavailable; keeping existing color contract");
        return true;
    }
    if(!p010) {
        // OBS libdshowcapture parity: an 8-bit format asks the card to tone map
        // an HDR source to SDR itself; without it HDR code values arrive as SDR.
        const bool ok=setTonemap(1,false);
        log::info("capture-elgato",std::format("8-bit format hardwareTonemap=1 requested (OBS parity) mk2={} applied={}",mk2,ok&&restore_));
        return true;
    }
    std::array<unsigned char,32> bytes{};
    ElgatoHdrPacket packet;
    if(properties_) {
        const auto low=read(properties_.Get(),packetLow,bytes.data(),16);
        const auto high=read(properties_.Get(),packetHigh,bytes.data()+16,16);
        if(SUCCEEDED(low)&&SUCCEEDED(high))packet=parseElgatoHdrPacket(bytes);
    }
    if(!packet.valid&&hid_) {
        std::array<unsigned char,32> usbBytes{};
        const bool usbRead=readElgatoUsbHdrPacket(*hid_,hidNewChipset_,usbBytes);
        if(usbRead){bytes=usbBytes;packet=parseElgatoHdrPacket(bytes);}
        log::info("capture-elgato",std::format("USB HID HDR packet read={} valid={}",usbRead,packet.valid));
    } else if(!packet.valid&&!mk2) {
        // The 4K X lacks the vendor property set; its extension unit is the
        // KSNODETYPE_DEV_SPECIFIC topology node of the same filter.
        Microsoft::WRL::ComPtr<IKsControl> control;Microsoft::WRL::ComPtr<IKsTopologyInfo> topology;DWORD nodes=0;
        if(SUCCEEDED(filter->QueryInterface(IID_PPV_ARGS(&control)))&&SUCCEEDED(filter->QueryInterface(IID_PPV_ARGS(&topology)))&&SUCCEEDED(topology->get_NumNodes(&nodes)))
            for(DWORD i=0;i<nodes;++i) {
                GUID type{};
                if(FAILED(topology->get_NodeType(i,&type))||type!=KSNODETYPE_DEV_SPECIFIC)continue;
                if(readElgato4kxHdrPacket(control.Get(),i,bytes))packet=parseElgatoHdrPacket(bytes);
                break;
            }
    }
    log::info("capture-elgato",std::format("HDR InfoFrame valid={} header={:02X}/{:02X}/{:02X} eotf={} peak={} maxCLL={} maxFALL={}",packet.valid,bytes[0],bytes[1],bytes[2],packet.eotf,packet.peak,packet.maxCll,packet.maxFall));
    const bool sourceHdr=packet.valid&&(packet.eotf==2||packet.eotf==3);
    // A bit depth alone never triggers HDR or a hardware write. Explicit space
    // is authoritative; auto only adopts a validated source InfoFrame.
    const bool wantHdr=space==1||space==2||(!space&&(sourceHdr||color.isHdrPath()));
    if(!wantHdr&&space!=3)return true;
    const DWORD desired=wantHdr?0:1;
    // Only the MK.2 contract is strict: other models may lack the vendor set.
    if(!setTonemap(desired,mk2))return false;
    if(!space&&sourceHdr) {
        const auto previous=color;
        applyCaptureColorOverride(color,packet.eotf==2?1:2);
        // InfoFrame declares EOTF, not YUV encoding or quantization. Preserve
        // explicit driver matrix/primaries; only fill their missing defaults.
        // Only the MK.2 driver follows the source: the 4K X (UVC) declares
        // BT.709 whatever arrives, which the graph rejects for PQ/HLG, so
        // other cards take BT.2020 like the manual HDR choice.
        color.matrixAssumed=color.primariesAssumed=true;
        if(mk2&&!previous.matrixAssumed&&previous.matrix!=pipeline::YuvMatrix::Unknown){color.matrix=previous.matrix;color.matrixAssumed=false;}
        if(mk2&&!previous.primariesAssumed&&previous.primaries!=pipeline::ColorPrimaries::Unknown){color.primaries=previous.primaries;color.primariesAssumed=false;}
    }
    if(wantHdr&&sourceHdr&&(space==0||(space==1&&packet.eotf==2)||(space==2&&packet.eotf==3))) {
        color.hdrMasteringPeakNits=packet.peak;
        color.hdrMaxCllNits=packet.maxCll;
        color.hdrMaxFallNits=packet.maxFall;
    }
    log::info("capture-elgato",std::format("P010 hardwareTonemap={} mk2={} manualSpace={} sourceEotf={} nativeHdrRequested={} fullRangeChroma={}",desired,mk2,space,packet.eotf,wantHdr,color.fullRangeChroma));
    return true;
}
ElgatoHdrControl::~ElgatoHdrControl() {
    if(restore_&&properties_) {
        const auto hr=properties_->Set(propertySet,tonemap,nullptr,0,&original_,sizeof(original_));
        record("Restore",tonemap,hr,sizeof(original_));
    }
}
}
