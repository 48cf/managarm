#include "ostrace.hpp"
#include "posix.bragi.hpp"

namespace posix {

constinit protocols::ostrace::Event ostEvtObservation{"posix.observation"};
constinit protocols::ostrace::Event ostEvtRequest{"posix.request"};
constinit protocols::ostrace::Event ostEvtLegacyRequest{"posix.legacyRequest"};
constinit protocols::ostrace::UintAttribute ostAttrRequest{"request"};
constinit protocols::ostrace::UintAttribute ostAttrTime{"time"};
constinit protocols::ostrace::UintAttribute ostAttrPid{"pid"};
constinit protocols::ostrace::BragiAttribute ostBragi{managarm::posix::protocol_hash};

constinit protocols::ostrace::Event ostEvtUprofThread{"uprof.thread"};
constinit protocols::ostrace::Event ostEvtUprofMmap{"uprof.mmap"};
constinit protocols::ostrace::Event ostEvtUprofMunmap{"uprof.munmap"};
constinit protocols::ostrace::UintAttribute ostAttrTid{"tid"};
constinit protocols::ostrace::UintAttribute ostAttrVm{"vm"};
constinit protocols::ostrace::UintAttribute ostAttrAddress{"address"};
constinit protocols::ostrace::UintAttribute ostAttrSize{"size"};
constinit protocols::ostrace::UintAttribute ostAttrOffset{"offset"};
constinit protocols::ostrace::UintAttribute ostAttrProt{"prot"};
constinit protocols::ostrace::BufferAttribute ostAttrCredentials{"credentials"};
constinit protocols::ostrace::BufferAttribute ostAttrComm{"comm"};
constinit protocols::ostrace::BufferAttribute ostAttrPath{"path"};

protocols::ostrace::Vocabulary ostVocabulary{
	ostEvtObservation,
	ostEvtRequest,
	ostEvtLegacyRequest,
	ostAttrRequest,
	ostAttrTime,
	ostAttrPid,
	ostBragi,
	ostEvtUprofThread,
	ostEvtUprofMmap,
	ostEvtUprofMunmap,
	ostAttrTid,
	ostAttrVm,
	ostAttrAddress,
	ostAttrSize,
	ostAttrOffset,
	ostAttrProt,
	ostAttrCredentials,
	ostAttrComm,
	ostAttrPath,
};

protocols::ostrace::Context ostContext{ostVocabulary};

} // namespace posix
