#include "SGASReceiverTrace.h"
#include "Engine/NetConnection.h"

namespace SGASReceiverTrace
{
namespace { FClassifier Policy = nullptr; }
void SetClassifier(FClassifier Classifier) { Policy = Classifier; }

#if UE_NET_TRACE_ENABLED
FNetTraceCollector* GetCollector(const FNetDeltaSerializeInfo& Params)
{
    if (!Policy || !Params.Reader || Params.Writer || !Params.Connection ||
        !Params.NetSerializeCB || Params.bUpdateUnmappedObjects || Params.bInternalAck)
        return nullptr;
    FNetTraceCollector* Collector = FNetTrace::GetCollectorAtVerbosity(
        Params.Connection->GetInTraceCollector(), ENetTraceVerbosity::Trace);
    return Collector && Collector->CanBeginPacketContentEvent() ? Collector : nullptr;
}

EDomain Classify(const UScriptStruct* Type, const void* Item)
{
    return Policy && Item ? Policy(Type, Item) : EDomain::Unknown;
}

void Emit(FNetTraceCollector* Collector, EDomain Domain, int64 Start, int64 End)
{
    if (Start < 0 || End <= Start || End > MAX_uint32 || !Collector->CanBeginPacketContentEvent())
        return;
    switch (Domain)
    {
    case EDomain::Combat: UE_NET_TRACE(SGASReceiverCombat, Collector, Start, End, ENetTraceVerbosity::Trace); break;
    case EDomain::Movement: UE_NET_TRACE(SGASReceiverMovement, Collector, Start, End, ENetTraceVerbosity::Trace); break;
    case EDomain::Noncombat: UE_NET_TRACE(SGASReceiverNoncombat, Collector, Start, End, ENetTraceVerbosity::Trace); break;
    case EDomain::SharedState: UE_NET_TRACE(SGASReceiverSharedState, Collector, Start, End, ENetTraceVerbosity::Trace); break;
    case EDomain::Header: UE_NET_TRACE(SGASReceiverHeader, Collector, Start, End, ENetTraceVerbosity::Trace); break;
    case EDomain::Invalid: UE_NET_TRACE(SGASReceiverInvalidArray, Collector, Start, End, ENetTraceVerbosity::Trace); break;
    default: UE_NET_TRACE(SGASReceiverUnknown, Collector, Start, End, ENetTraceVerbosity::Trace); break;
    }
}
#endif
}
