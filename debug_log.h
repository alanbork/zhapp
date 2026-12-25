#ifndef ZHAPP_DEBUG_LOG_H
#define ZHAPP_DEBUG_LOG_H

/*
 * Crash diagnostics.  TRACE_* appends one line to debug.log beside the
 * executable, stamped with thread id and file:line.  Timestamps are
 * seconds.milliseconds since the first ZhappTraceInstall or trace event
 * (whichever came first); ZhappTraceInstall also writes one absolute
 * "session-start" anchor line so the relative times can be correlated with
 * the wall-clock records in zhapp-shutdown.log.  ZhappTraceInstall registers
 * an unhandled-exception filter that records the faulting exception before
 * process death.  Everything is fire-and-forget and implemented in
 * debug_log.cpp.
 */
void ZhappTraceInstall();
void ZhappTraceEvent(const char *file, unsigned long line,
                     const char *event, const char *detail);

#define TRACE_EVENT(event) \
    ZhappTraceEvent(__FILE__, (unsigned long)__LINE__, event, 0)
#define TRACE_EVENT_DETAIL(event, detail_text) \
    ZhappTraceEvent(__FILE__, (unsigned long)__LINE__, event, detail_text)
#define TRACE_ASSERT(condition, event) \
    do { if (!(condition)) ZhappTraceEvent(__FILE__, (unsigned long)__LINE__, \
                                           "ASSERT:" event, 0); } while (0)

/* Zero-payload step marker for crash triangulation: logs file:line of the
   call site with the fixed tag "here".  The line number is the sequence --
   no numbering bookkeeping, no gaps possible.  Not for use as a named
   event; use TRACE_EVENT/TRACE_EVENT_DETAIL when a tag or payload helps. */
#define ATLINE ZhappTraceEvent(__FILE__, (unsigned long)__LINE__, "atline", 0)

#endif /* ZHAPP_DEBUG_LOG_H */