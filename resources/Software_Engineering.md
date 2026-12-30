# Software engineering field guide

Sixty-two patterns for keeping a codebase understandable, reliable and changeable. Each row names warning signs and a practical response. Examples are cues, not automatic defects. Evaluate consequences, constraints and the system's actual contract.

## Boundaries and structure

| Pattern | Examples | Practical edit |
|---|---|---|
| **E01** Unclear ownership | Two caches for one resource · Validation in unrelated modules · Three config loaders · Duplicate retry layers · Business rules in a view | Find the authoritative owner and move the rule there. Check callers before removing another path. |
| **E02** Mixed responsibilities | Parser writes files · UI chooses database queries · Logger changes control flow · Serializer sends requests · Domain model reads environment variables | Separate decisions from I/O where that makes behavior easier to test and change. A small cohesive function need not become several classes. |
| **E03** Leaky boundaries | Storage rows exposed as API · Internal paths in errors · UI reaches into repository internals · Transport types govern domain rules · Raw child-process output treated as a model | Define the boundary's data and error contract. Adapt at the edge and test incompatible inputs. |
| **E04** Premature abstraction | Interface with one speculative use · Plugin system for a fixed command · Generic factory for two constants · Deep inheritance for formatting · Framework for one script | Start with the concrete behavior. Introduce a seam when an actual variation or testing boundary warrants it. |
| **E05** Misleading abstraction | Common helper with hidden exceptions · Base class with unused methods · Generic retry that repeats writes · Shared parser that changes meaning by caller · Utility importing application state | Name and expose the varying policy, or split the abstraction along real differences. |
| **E06** Duplicated decisions | Two tax formulas · Copied permission checks · Separate file-format rules · Repeated timeout policy · Divergent status mappings | Centralize a shared rule when instances must change together. Similar-looking code with independent reasons to change may remain separate. |
| **E07** Dependency tangles | Cyclic imports · Domain layer imports UI · Tests need production startup · Helpers depend on global app state · One module initializes another on import | Make dependencies point toward stable contracts. Remove initialization side effects and test the smaller unit in isolation. |
| **E08** Unbounded change | Rename requires ten unrelated edits · Public API changes without migration · Internal refactor changes output · Cleanup mixed with a bug fix · Generated files edited by hand | Trace callers and compatibility first. Split independent changes and keep a clear rollback or migration path. |

## Code and state

| Pattern | Examples | Practical edit |
|---|---|---|
| **E09** Names conceal meaning | `data` for a deadline · `flag` with inverted meaning · `process` for deletion · `count` without units · `result` for a cached error | Name the role, unit or consequence at the point of use. Avoid redundant type labels. |
| **E10** Excessive indirection | One-line wrapper chain · Factory returning a factory · Alias for an already clear method · Pass-through service · Callback that only forwards arguments | Follow a real call from entry to result. Inline layers that add no meaningful boundary or policy. |
| **E11** Long decision paths | Nested status branches · Multiple early mutations · Condition repeated across screens · Interleaved parsing and saving · Cleanup buried in success branch | Make states and transitions explicit, use guard clauses where helpful, and test each meaningful path. |
| **E12** Magic values | Bare timeout number · Hard-coded buffer size · Repeated status integer · Unexplained retry count · Unitless conversion factor | Name values with units and rationale where needed. Keep a literal when its meaning is already obvious. |
| **E13** Invalid state representable | Success plus error simultaneously · Negative item count · Closed handle marked open · Missing owner on active job · Independent flags for exclusive modes | Model exclusive states directly and validate construction and transitions. Test invalid combinations at boundaries. |
| **E14** Hidden mutation | Getter updates a cache unexpectedly · Helper changes its input · Shared default list accumulates values · Formatting modifies a record · Global config changes during a request | Make mutation explicit and local, or return a new value. Document ownership and check affected callers. |
| **E15** Resource lifetime gaps | File left open on error · Child process not reaped · Lock held during network call · Timer outlives screen · Callback retains dead owner | Tie resources to a clear lifetime, use language-supported cleanup and exercise failure and cancellation paths. |
| **E16** Unsafe concurrency assumptions | Shared counter without synchronization · Check then write races · Callback after destruction · Mutable cache read during update · Lock order differs across paths | Specify ownership and synchronization, minimize shared mutation, and test the invariant under controlled concurrency. |

## Reliability and security

| Pattern | Examples | Practical edit |
|---|---|---|
| **E17** Trusting inputs | Unchecked file length · Invalid enum from config · Path traversal · Malformed IPC message · Integer overflow in allocation | Validate type, range and size at each trust boundary. Reject invalid input before side effects. |
| **E18** Silent failure | Catch and continue · Failed write reported as saved · Missing config becomes empty · Ignored subprocess exit · Partial parse treated as complete | Propagate or handle the error with useful context. Verify the caller cannot mistake failure for success. |
| **E19** Fragile recovery | Retrying a non-idempotent write · Infinite reconnect · Retry without backoff · Overwriting the only good file · Repeating a timed-out payment | Determine whether the prior action completed. Use bounded retries only where safe and preserve recoverable state. |
| **E20** Partial operations | Half-written config · Database update without related event · Interrupted migration · Export missing final records · Failed cleanup after replacement | Choose an atomic boundary or a documented recovery protocol. Inject a failure between steps and verify the resulting state. |
| **E21** Lost context | Error says only failed · No affected filename · Nested cause discarded · Timeout lacks operation name · Logs omit correlation identifier | Include enough safe context to diagnose the failure. Exclude credentials and sensitive payloads. |
| **E22** Excess privilege | Writable credentials for reads · Shell execution for plain file access · Broad filesystem access · Shared administrator token · Public debug endpoint | Grant the smallest required access and verify denial paths. Review privileges when responsibilities change. |
| **E23** Unsafe output | String-built SQL · Unescaped HTML · Shell command assembled from input · Terminal control sequences from untrusted text · Secrets in logs | Use parameterized or context-appropriate encoding APIs and test hostile input at the actual sink. |
| **E24** Undefined limits | Unlimited upload · Unbounded queue · Recursive parse without depth limit · Endless subprocess output · Cache without eviction | Set appropriate size, time and capacity limits. Report rejection or backpressure and test boundary values. |

## Documentation and comments

| Pattern | Examples | Practical edit |
|---|---|---|
| **E25** Unusable starting instructions | Missing prerequisites · Wrong working directory · Undocumented environment variable · No build command · Setup assumes a populated database | Walk through setup from a clean environment. Record prerequisites, commands and expected outcome. |
| **E26** Documentation drift | Removed CLI flag in README · Old endpoint example · Moved module in architecture map · Incorrect default · Stale screenshot of a workflow | Update docs with behavior changes. Automate focused checks for commands, links or examples where practical. |
| **E27** Duplicated authority | Different install steps in three files · API rules copied into a tutorial · Two configuration tables · Conflicting support contacts · Multiple definitions of a metric | Choose a maintained source of truth and link to it. Keep local context only when it serves the reader. |
| **E28** Missing operational knowledge | No restore procedure · Undocumented migration ordering · No service ownership · Unknown failure alert · Rollback command absent | Document the task an operator must perform, prerequisites and verification. Rehearse consequential procedures safely. |
| **E29** Comments narrate syntax | Increment counter · Return result · Loop over items · Set variable to true · Call save function | Remove redundant narration. Use comments for intent, constraints and non-obvious consequences that code cannot express. |
| **E30** Stale or misleading comments | TODO for completed work · Wrong units · Claimed thread safety without a lock · Old workaround rationale · Comment contradicts return value | Check comments when changing their code. Correct or remove false claims. Retain relevant rationale and its conditions. |
| **E31** Missing rationale | Unexplained compatibility branch · Surprising ordering constraint · Unusual timeout · Data retained after deletion request · Algorithm chosen for a specific bound | Record the constraint and why it matters near the decision. Link a dated decision record for wider tradeoffs. |
| **E32** Unclear public contracts | Ownership unspecified · Nullability omitted · Error cases absent · Units unstated · Threading assumptions hidden | Document inputs, outputs, units, side effects and failure modes that callers need. Verify examples against the implementation. |

## Verification and maintenance

| Pattern | Examples | Practical edit |
|---|---|---|
| **E33** Tests mirror internals | Assert private helper call order · Mock every dependency · Snapshot an implementation object · Check exact loop count · Test a constant against itself | Assert observable behavior and invariants. Keep interaction checks where call order or count is part of the contract. |
| **E34** Missing edge coverage | Empty file · Maximum integer · Permission denied · Interrupted write · Duplicate request | Pick cases from the contract and likely failures. Add a regression that fails for the original defect and passes after the fix. |
| **E35** Flaky checks | Wall-clock sleep · Shared fixed port · Network-dependent unit test · Random seed not recorded · Test order changes results | Control time, isolate resources and use deterministic fixtures. Keep a separate bounded integration check for real boundaries. |
| **E36** Untested integration | Parser passes but CLI fails · Config loads but service ignores it · Mocked export differs from file · Library builds but packaging omits it · Migration passes only on an empty database | Exercise a representative path through the real boundary and inspect its output. Keep slower checks proportional to risk. |
| **E37** Unmeasured optimization | Cache added without profiling · Complex lock-free queue · Allocation removed from a cold path · Batch size guessed · Index added without query evidence | Measure a representative workload and its bottleneck first. Compare correctness, latency and resource use after the change. |
| **E38** Dependency drift | Unsupported library · Unpinned deployment version · Unknown license · Unused package · Upgrade without compatibility check | Inventory direct dependencies, ownership and supported versions. Remove unused packages and test upgrades against real interfaces. |
| **E39** Risky migrations | Destructive schema change · Rename breaks old clients · Backfill cannot resume · Missing backup verification · Rollback assumes lost data returns | Plan compatibility, resumability and recovery before changing data. Test with representative existing records and a failure midway. |
| **E40** Unreviewable handoff | Unrelated edits bundled · Checks described but not run · Known failure omitted · No reproduction steps · Deployment claimed after local build | Give reviewers the behavior change, evidence, remaining risk and exact reproduction or verification steps. |

## Engineering principles

| Pattern | Examples | Practical edit |
|---|---|---|
| **E41** SOLID: Single Responsibility | Parser sends mail · View calculates tax · Logger changes state · Model reads config · Exporter schedules jobs | Group code by reason to change. Check whether a policy change forces unrelated responsibilities to change together. |
| **E42** SOLID: Open–Closed | Repeated type switches · New format edits every caller · Conditionals across plugins · Hard-coded provider list · Forked transport logic | Add a stable extension point when real variations recur. Test an additional implementation without changing established behavior. |
| **E43** SOLID: Liskov Substitution | Subclass rejects valid input · Override drops an error · Derived collection breaks ordering · Replacement changes ownership · Mock ignores timeouts | Check that a substitute honors the base contract, including invariants and failure behavior. Prefer composition when it cannot. |
| **E44** SOLID: Interface Segregation | Read client must implement write · Stub methods throw · Large callback contract · Consumer imports unused operations · Test implements unrelated methods | Offer focused interfaces matching real callers. Verify each consumer needs the operations it receives. |
| **E45** SOLID: Dependency Inversion | Domain creates HTTP client · Policy imports storage driver · Test starts production service · Business rule reads environment · Core owns UI widget | Depend on a contract owned by the policy where substitution matters. Wire concrete implementations at the boundary. |
| **E46** DRY | Repeated authorization rule · Copied pricing formula · Divergent status mapping · Duplicate format specification · Two timeout policies | Unify knowledge that must change together. Keep independent similarities separate and test the shared rule at its callers. |
| **E47** KISS | Framework for one script · Nested factories · Complex state for one toggle · Custom parser for a simple format · Extra service without a need | Choose the simplest design that meets actual requirements. Verify it handles the expected failure paths. |
| **E48** YAGNI | Unused plugin API · Speculative database adapter · Config for an imaginary mode · Reserved fields without a contract · Generalized workflow for one case | Defer functionality until a concrete need exists. Preserve inexpensive extension seams when a known constraint justifies them. |
| **E49** SoC | UI embeds SQL · Parser controls retries · Domain rule formats HTML · Storage manages notifications · Handler computes pricing | Separate concerns at useful boundaries and test each responsibility. Avoid splitting cohesive code solely to increase file count. |
| **E50** High Cohesion | Module mixes dates and billing · Class owns unrelated caches · File groups random utilities · Service spans two workflows · Package combines parsing and deployment | Gather behavior around a clear purpose. Check that changes to one purpose mostly stay within its owner. |
| **E51** Low Coupling | Caller reads private fields · Module imports concrete UI · Shared global mutable state · Change requires synchronized releases · Test needs unrelated database | Reduce unnecessary knowledge across boundaries. Check callers through stable contracts while preserving necessary explicit dependencies. |
| **E52** Composition over Inheritance | Subclass disables methods · Deep override chain · Shared base for unrelated types · Multiple inheritance for helpers · Derived type changes invariants | Assemble behavior from collaborators when inheritance cannot preserve a true subtype contract. Keep inheritance when substitution is sound. |
| **E53** Law of Demeter | Caller walks nested objects · UI reaches through service to database · Chain modifies internal state · Test configures deep mocks · Consumer knows storage layout | Ask a direct collaborator for the needed operation. Avoid wrappers when the object graph is a deliberate public data structure. |
| **E54** Principle of Least Astonishment | Getter deletes cache · Save silently publishes · Sort mutates shared input · Empty filter selects all · Retry repeats payment | Align names and behavior with the documented contract. Test side effects and make consequential surprises explicit. |
| **E55** Fail Fast | Invalid config accepted at startup · Bad input fails after write · Missing dependency found mid-job · Overflow detected after allocation · Unknown mode silently defaults | Validate required assumptions early and return a clear error before side effects. Defer checks when the required information is not yet available. |
| **E56** Fail Safe | Authorization error grants access · Failed write replaces good data · Timeout marks payment complete · Missing setting disables protection · Crash exposes secrets | Choose a safe state for the specific failure and preserve recovery. Test that an error cannot produce an unsafe success. |
| **E57** Defensive Programming | Unchecked file length · Null handle from library · Untrusted terminal escape · Invalid config range · Unexpected child exit | Validate at trust boundaries and check external failures. Avoid redundant checks inside code whose invariants are already enforced. |
| **E58** Design by Contract | Unstated input range · Ambiguous ownership · Missing postcondition · Hidden mutation · Undefined error case | State caller obligations, guarantees and invariants. Test valid and invalid cases at the boundary where the contract applies. |
| **E59** Information Hiding | Public mutable cache · Exposed storage schema · Caller edits internal flags · Public temporary path · Internal representation in API | Expose the operations consumers need and keep changeable decisions private. Check that callers do not depend on internal layout. |
| **E60** SSOT | Two canonical config files · Conflicting install steps · Duplicate user records · Separate permission lists · Repeated metric definitions | Establish an authoritative source and derive or link other views. Verify synchronization where multiple copies are unavoidable. |
| **E61** AHA (Avoid Hasty Abstractions) | Generic helper after one use · Shared base for similar names · Premature plugin framework · Configurable one-off branch · Common wrapper with exceptions | Allow real variations to reveal their shared rule before extracting it. Revisit duplication when changes must move together. |
| **E62** Boy Scout Rule | Misleading nearby name · Broken adjacent comment · Dead local variable · Repeated tiny check · Stale example touched by a fix | Leave the touched area clearer with a small relevant improvement. Avoid unrelated refactors that enlarge risk or obscure the requested change. |

## Worked example

A command writes configuration directly to its destination and reports success even when the write fails. First reproduce the failure with a controlled write error. Change the command to write a temporary file in the same directory, check write and close errors, and replace the destination only after a successful write using the platform's appropriate atomic replacement operation. Return a nonzero exit status and a useful error if any step fails. Clean up the temporary file. Test a successful save, a failed write and a failed replacement, checking that the old configuration remains readable. Atomic replacement and crash durability are distinct. If durability is required, account for file and directory synchronization on the supported platforms.

## Review checklist

- [ ] Trace changed behavior through its callers and boundaries. Identify what must remain compatible.
- [ ] Check invalid input, failure, cancellation, resource cleanup and recovery where relevant.
- [ ] Run focused tests after the last edit and exercise the real integration path when a unit test cannot prove it.
- [ ] Update affected instructions, examples, contracts and rationale. Run or verify them where practical.
- [ ] Record the location, pattern ID, consequence, proposed change and a check that can disprove the fix.

A pattern is a prompt for judgment, not a mandate to refactor. Preserve deliberate duplication, low-level code, comments and dependencies when their concrete benefits outweigh their maintenance cost.
