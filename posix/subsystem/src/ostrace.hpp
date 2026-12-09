#include <protocols/ostrace/ostrace.hpp>

namespace posix {

extern protocols::ostrace::Context ostContext;
extern protocols::ostrace::Event ostEvtObservation;
extern protocols::ostrace::Event ostEvtRequest;
extern protocols::ostrace::Event ostEvtLegacyRequest;
extern protocols::ostrace::UintAttribute ostAttrRequest;
extern protocols::ostrace::UintAttribute ostAttrTime;
extern protocols::ostrace::UintAttribute ostAttrPid;
extern protocols::ostrace::BragiAttribute ostBragi;

// Events of the user-space profiler, see uprof.hpp.
extern protocols::ostrace::Event ostEvtUprofThread;
extern protocols::ostrace::Event ostEvtUprofMmap;
extern protocols::ostrace::Event ostEvtUprofMunmap;
extern protocols::ostrace::UintAttribute ostAttrTid;
extern protocols::ostrace::UintAttribute ostAttrVm;
extern protocols::ostrace::UintAttribute ostAttrAddress;
extern protocols::ostrace::UintAttribute ostAttrSize;
extern protocols::ostrace::UintAttribute ostAttrOffset;
extern protocols::ostrace::UintAttribute ostAttrProt;
extern protocols::ostrace::BufferAttribute ostAttrCredentials;
extern protocols::ostrace::BufferAttribute ostAttrComm;
extern protocols::ostrace::BufferAttribute ostAttrPath;

} // namespace posix
