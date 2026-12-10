// Death tests abort() a child process on purpose. On Windows, abort() can also
// invoke Windows Error Reporting, which may show a dialog or collect a crash
// dump and keep the test waiting. Turn that off for the test binary only; the
// production binaries keep the default behaviour.
#ifdef _WIN32
#include <stdlib.h>
#include <windows.h>

namespace {

const bool kNoCrashDialogs = [] {
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
  return true;
}();

}  // namespace
#endif
