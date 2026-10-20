# Stock WDK makefile entry point.  The WDK build environment defines
# NTMAKEENV; retaining this include keeps the project compatible with the
# WinDDK 7600.16385.1 build.exe workflow.
!INCLUDE $(NTMAKEENV)\makefile.def
