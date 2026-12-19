// OLY · director: persistence port for the persistent director control plane.
//
// Implementations own the mutable per-session director head, immutable injections,
// immutable recalls and idempotent command receipts. Callers pass already-signed
// command identities and canonical request digests; an adapter re-checks the digest,
// world permissions and session/seal state inside its transaction and never turns an
// ambiguous COMMIT into a definite negative answer.
#pragma once

#include "oly/director/director.hpp"

#include <memory>

namespace oly::director {

class DirectorStore {
public:
    virtual ~DirectorStore() = default;

    virtual Result<DirectorStateResult> pause(const PauseDirectorRequest& request) = 0;
    virtual Result<DirectorStateResult> resume(const ResumeDirectorRequest& request) = 0;
    virtual Result<DirectorStateResult> step(const StepDirectorRequest& request) = 0;
    virtual Result<DirectorStateResult> set_rate(const SetDirectorRateRequest& request) = 0;
    virtual Result<DirectorInjectionResult> inject(const InjectDirectorRequest& request) = 0;
    virtual Result<DirectorRecallResult> recall(const RecallDirectorRequest& request) = 0;

    // Bounded read faces. Every read checks the reader's world read permission inside
    // the same transaction that produced the rows and never materializes a state row.
    virtual Result<DirectorState> get_state(const GetDirectorStateRequest& request) = 0;
    virtual Result<DirectorInjectionPage> list_injections(
        const ListDirectorInjectionsRequest& request) = 0;
    virtual Result<DirectorRecallPage> list_recalls(
        const ListDirectorRecallsRequest& request) = 0;
};

} // namespace oly::director
