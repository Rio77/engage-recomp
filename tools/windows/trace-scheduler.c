/* Extract classic kernel thread scheduling events for two thread IDs from WPR. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <evntrace.h>
#include <evntcons.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static ULONG ids[2];
static const GUID thread_provider = {
    0x3d6fa8d1, 0xfe05, 0x11d0, {0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c}
};

static ULONG read_id(const BYTE *data) {
    ULONG id;
    memcpy(&id, data, sizeof id);
    return id;
}

static int wanted(ULONG id) {
    return id && (id == ids[0] || id == ids[1]);
}

static VOID WINAPI event_callback(PEVENT_RECORD event) {
    if (!IsEqualGUID(&event->EventHeader.ProviderId, &thread_provider)) return;
    const BYTE *data = event->UserData;
    unsigned opcode = event->EventHeader.EventDescriptor.Opcode;
    long long ticks = event->EventHeader.TimeStamp.QuadPart;
    if (opcode == 36 && event->UserDataLength >= 16) {
        ULONG incoming = read_id(data), outgoing = read_id(data + 4);
        if (wanted(incoming) || wanted(outgoing))
            printf("%lld,switch,%lu,%lu,%u,%lu\n", ticks, incoming, outgoing,
                   (unsigned)data[14], (ULONG)event->BufferContext.ProcessorIndex);
    } else if (opcode == 50 && event->UserDataLength >= 4) {
        ULONG ready = read_id(data);
        if (wanted(ready))
            printf("%lld,ready,%lu,%lu,0,%lu\n", ticks, ready, event->EventHeader.ThreadId,
                   (ULONG)event->BufferContext.ProcessorIndex);
    }
}

int wmain(int argc, wchar_t **argv) {
    if (argc != 4) {
        fputs("Usage: trace-scheduler trace.etl thread1 thread2\n", stderr);
        return 2;
    }
    ids[0] = wcstoul(argv[2], NULL, 10);
    ids[1] = wcstoul(argv[3], NULL, 10);
    EVENT_TRACE_LOGFILEW log = {0};
    log.LogFileName = argv[1];
    log.ProcessTraceMode = PROCESS_TRACE_MODE_EVENT_RECORD | PROCESS_TRACE_MODE_RAW_TIMESTAMP;
    log.EventRecordCallback = event_callback;
    TRACEHANDLE trace = OpenTraceW(&log);
    if (trace == INVALID_PROCESSTRACE_HANDLE) {
        fprintf(stderr, "OpenTraceW failed: %lu\n", GetLastError());
        return 1;
    }
    fprintf(stderr, "Trace frequency: %lld Hz; lost events: %lu\n",
            log.LogfileHeader.PerfFreq.QuadPart, log.LogfileHeader.EventsLost);
    puts("ticks,event,incoming,outgoing,old_state,cpu");
    ULONG error = ProcessTrace(&trace, 1, NULL, NULL);
    CloseTrace(trace);
    if (error != ERROR_SUCCESS) fprintf(stderr, "ProcessTrace failed: %lu\n", error);
    return error != ERROR_SUCCESS;
}
