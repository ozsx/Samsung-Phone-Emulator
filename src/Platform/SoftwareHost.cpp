// The reference rasterizer handles GPU operations when Metal is unavailable.
#include "HostGpu.hpp"
#include "HostVideo.hpp"
#include "GpuMetal.hpp"
#include "Ir3MslHost.hpp"

bool HostGpu::Available() { return false; }
bool HostGpu::ScaleRgba(const Types::U8* source, Types::U8* destination, const Scale& scale) { return false; }
bool HostVideo::Available() { return false; }
HostVideo::Decoder* HostVideo::Create(Codec codec) { return nullptr; }
void HostVideo::Destroy(Decoder* decoder) {  }
bool HostVideo::Decode(Decoder* decoder, const Types::U8* annexB, Types::U64 bytes, Types::U64 timestamp) { return false; }
void HostVideo::Flush(Decoder* decoder) {  }
bool HostVideo::TakeFrame(Decoder* decoder, Frame& frame) { return false; }
Types::U32 HostVideo::PendingFrames(Decoder* decoder) { return 0; }
bool GpuMetal::Dispatch(const GpuMemory::Space& space, const DispatchRequest& request) { return false; }
bool GpuMetal::GeometrySupported() { return false; }
bool GpuMetal::BuildGeometry(const GpuMemory::Space& space, const GeometryRequest& request) { return false; }
bool GpuMetal::HasGeometry(Types::U64 key) { return false; }
Types::U64 GpuMetal::GeometryBytes() { return 0; }
void GpuMetal::ReleaseGuestResources() {  }
Types::U64 GpuMetal::NativeTextureBytes() { return 0; }
Types::U64 GpuMetal::DecodedTextureBytes() { return 0; }
void GpuMetal::ReleaseGeometry(Types::U64 key) {  }
void GpuMetal::ReleaseAllGeometry() {  }
bool GpuMetal::Draw(const GpuMemory::Space& space, const DrawRequest& request) { return false; }
bool GpuMetal::Enabled() { return false; }
Types::U8* GpuMetal::GmemStorage(Types::U64 bytes) { return nullptr; }
bool GpuMetal::Fill(const GpuMemory::Space& space, Surface::View& view, Types::U32 x, Types::U32 y, Types::U32 width, Types::U32 height, const Types::U8* packed, Types::U32 byteMask) { return false; }
bool GpuMetal::Copy(const GpuMemory::Space& space, Surface::View& source, Types::U32 sourceX, Types::U32 sourceY, Surface::View& destination, Types::U32 destinationX, Types::U32 destinationY, Types::U32 width, Types::U32 height, Types::U32 sourceSamples, Types::U32 destinationSamples, Types::U32 mode) { return false; }
bool GpuMetal::Pending() { return false; }
bool GpuMetal::PendingWrites(Types::U64 iova, Types::U64 bytes) { return false; }
void GpuMetal::Flush() {  }
bool GpuMetal::Read(const GpuMemory::Space& space, Types::U64 iova, void* data, Types::U64 bytes) { return GpuMemory::Read(space, iova, data, bytes); }
void GpuMetal::SetCompletionNotifier(void (*notifier)()) {  }
Types::U64 GpuMetal::Submit() { return 0; }
void GpuMetal::Kick() {  }
bool GpuMetal::Completed(Types::U64 ticket) { return true; }
bool GpuMetal::Timing(Types::U64 ticket, TicketTiming& timing) { return false; }
void GpuMetal::WaitForTicket(Types::U64 ticket) {  }
bool GpuMetal::DeferWrite(const GpuMemory::Space& space, Types::U64 iova, const void* data, Types::U64 bytes) { return false; }
const GpuMetal::Counters& GpuMetal::Totals() { static const Counters totals = {}; return totals; }
void GpuMetal::ResetTotals() {  }
void GpuMetal::ReportRefusals() {  }
bool Ir3MslHost::Available() { return false; }
bool Ir3MslHost::Run(const RunRequest& request, std::vector<Types::U32>& fullOut, std::string& error) { error = "Metal is unavailable on Linux"; return false; }
bool Ir3MslHost::CompileLibrary(const std::string& source, std::string& error) { error = "Metal is unavailable on Linux"; return false; }

