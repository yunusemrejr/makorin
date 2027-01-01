# Harness engineering field guide

What a long audit of one terminal coding-agent harness taught, written so it applies to any harness. A harness is everything between the user and the model: prompt assembly, the tool loop, permissions, memory, recovery, cost control and the interface.

Most lessons here come from a defect that was found, fixed and tested. A few are design judgments. Those are marked *(judgment)*.

**How to use it.** Building something new: read sections 1 to 3, then use the checklists in section 16. Fixing something that misbehaves: start with the symptom table in section 15.

## Contents

1. [Ten rules that matter most](#1-ten-rules-that-matter-most)
2. [The turn loop](#2-the-turn-loop)
3. [Tool results and side effects](#3-tool-results-and-side-effects)
4. [Interruption, steering and follow-ups](#4-interruption-steering-and-follow-ups)
5. [State, journals and recovery](#5-state-journals-and-recovery)
6. [Context and compaction](#6-context-and-compaction)
7. [Cost, tokens and limits](#7-cost-tokens-and-limits)
8. [Providers](#8-providers)
9. [Subagents](#9-subagents)
10. [Instructions versus mechanisms](#10-instructions-versus-mechanisms)
11. [Verification and review](#11-verification-and-review)
12. [Permissions and trust](#12-permissions-and-trust)
13. [External tools and MCP](#13-external-tools-and-mcp)
14. [Terminal interface](#14-terminal-interface)
15. [Symptom to cause table](#15-symptom-to-cause-table)
16. [Checklists](#16-checklists)
17. [Testing and debugging method](#17-testing-and-debugging-method)
18. [Open questions](#18-open-questions)

## 1. Ten rules that matter most

1. **Record what happened, not what you assume happened.** "The server said no" and "we never heard back" need different words in your data. Merging them breaks recovery.
2. **Every safety stop needs a way out.** If the user says "continue" and gets the same refusal twice, the stop is a bug, however well reasoned.
3. **Never swallow user input.** Each submitted message ends in one visible place: the running turn, the next request, or back in the prompt.
4. **A message sent while the agent works is about that work** unless the user says otherwise.
5. **If a behavior matters, enforce it in code.** Prompt text is a request. Models forget it, and old copies of it survive upgrades.
6. **"Unknown" is a number you owe the user.** Show unknown cost as unknown, say why, and fill it in when you learn more.
7. **Keep identity stable.** Requests, tasks, calls and workers need IDs that survive retries, rewording and restarts.
8. **One question, one function.** If two places decide "is this call read-only?", they will disagree.
9. **Test the path the user takes.** Press the real keys in a real terminal against a fake provider.
10. **A green test run proves only what the tests touch.** One real session log found more serious defects than a fully green suite had.

## 2. The turn loop

A turn is: build context, ask the model, run its tool calls, repeat, then decide whether the work is finished.

### Invariants

- Every tool call gets exactly one result, placed directly after its group. Providers reject the whole conversation otherwise. This must hold after cancellation, timeout, a crash in the third of five calls, and compaction.
- Calls that did not run still need a result that says so, for example `not_executed` with a reason.
- Save finished rounds when they finish. If you save only at the end of a turn, a cancel or protocol error throws away everything the agent learned.
- A reply cut off by the output limit is not an answer. Ask for the rest and join the parts. Returning only the final part looks like a complete but strange reply.
- Keep the last permitted model call for interpreting results. A loop that spends it on another tool call ends with no answer.

### Stopping

Use several independent limits: rounds, wall-clock time, spending, repeated failures and repeated identical actions. A model can defeat any one of them without trying.

- Detect repetition from the **effect**, not the text. The same read after a file changed is new information. The same read with nothing changed is a loop.
- When you skip a duplicate, return a receipt that names the earlier result. An error invites another attempt.
- Waiting is different from looping. Give polling its own deadline so a slow build does not look like a stuck agent.
- When a limit ends the turn, append a report. Do not write it over a tool result.

### Parallel tool calls

Separate two parts: the part that runs at the same time, and the part that records outcomes in order. Keep journal writes and state changes out of the first. When a new tool joins the parallel path, test it in both the parallel and the single path. Policy tends to get copied into one and missed in the other.

## 3. Tool results and side effects

### Use more than two outcomes

| Outcome | Meaning | Safe to repeat? |
| --- | --- | --- |
| confirmed | It ran and replied. | Not needed |
| failed, answered | The other side refused or reported an error. | Usually, after a change |
| not sent | It never left the harness. | Yes |
| unknown | It was sent and no reply arrived. | Not until inspected |
| skipped | The harness chose not to run it. | Depends on the reason |

The costliest defect in this project came from merging rows two and four. A server replied "unknown action". The harness recorded "unknown effect". Later, "go on" was refused to protect the user from a danger that did not exist.

To tell them apart you need an event written **just before sending**. Then no dispatch event means not sent, a dispatch without a reply means unknown, and any reply at all means answered.

### Scope the block to the action

An unknown effect should block *repeating that exact action*. Blocking the whole tool also blocks the reads that would reveal what happened. If one browser click is uncertain, the agent still has to look at the page.

### Exit codes are evidence, not verdicts

- A search with no matches exits nonzero. That is an answer.
- `ls a; ls missing` prints useful output and exits nonzero. Recording it as a failure forces cleanup work later.
- A test runner can print failures and exit zero behind a pipe. Use `pipefail` and read the output.
- Combine the exit code, the kind of command, the output and any declared expectation. Keep the original code visible.

### File edits

- Write the intent, then the change, then the result. After a crash, compare the three with the file.
- Keep a snapshot so "did the user edit this too?" has an answer. Never overwrite a change you did not make.
- Ambiguous edit locations must fail. A patch with little context can land in the wrong function and still apply cleanly.
- Preserve line endings, encoding and permissions.
- Refuse unsupported parts of a patch by name. Applying the rest in silence is worse than failing.

### Error messages are prompts

The model reads errors and acts on them. A good one says what went wrong, whether repeating will help, and what to do instead. "HTTP 202" caused four identical retries of a search. "The site is asking for a bot check; repeating will not help; use the browser" ends the loop.

If the same argument mistake appears several times in a log, fix the tool, not the model. Accept the harmless variation, or put the requirement where the model looks when it writes the call.

## 4. Interruption, steering and follow-ups

Users find most of the serious problems here because this is where they are impatient and the state is complicated.

### What each input should do

| Moment | Input | Expected |
| --- | --- | --- |
| Turn running | Message + Enter | Joins the turn at the next safe point, with a visible confirmation |
| Turn just ended | Message + Enter | Becomes the next request automatically |
| Turn running | Harmless command | Runs now |
| Turn running | Command that changes settings | Held, and the user is told |
| Turn running | Ctrl-C | Stops quickly, keeps finished work, says what remains |
| After Ctrl-C | "go on" | Resumes the same request |
| After Ctrl-C | A new instruction | Joins the interrupted goal |
| Goal paused on a question | An ordinary question | Answered without resuming the goal |

### Lessons

- **Do not hide the main action behind a special key.** Here, Enter did nothing during a turn and only a control key sent a message. The session log held zero mid-turn messages although the user had tried. An input feature with zero uses is broken, not unpopular.
- **There is always a race at the end of a turn.** The turn can close between the keypress and the handoff. Decide what happens then, and test it.
- **Accepted is not the same as read.** A message can be queued and the turn can die before using it. Give it back.
- **Do not replace the objective with the follow-up.** If "use your subagents properly" becomes the whole task, every reviewer afterwards judges the work against that sentence. Keep the objective and add the new message with precedence.
- **Cancel narrowly.** Stop what is in flight. Killing idle helpers also destroys their state, such as logged-in pages and open tabs.
- **Cancellation must reach everywhere:** retries with backoff, child processes of child processes, reviewers, workers, and hooks that detach themselves.
- **After new input, clear the old conclusions.** Plans, "already reviewed" marks and completion claims made before the message no longer vouch for the work.

## 5. State, journals and recovery

An append-only event log is a good base. It gives you recovery, history, accounting and debugging from one source.

- **State is a fold over events.** Live state and replayed state should come from the same function. Test by reopening and comparing.
- **Old logs must stay readable.** When you correct a classification, apply it during replay as well. Users need the fix most in the session that is already stuck.
- **Correct with new events.** To price old calls, add a "priced" event that moves an amount from unknown to estimated. Do not rewrite history. Make it safe to apply twice.
- **Expect a torn final line.** A crash can leave a partial record. Keep the bytes and continue.
- **Write incremental events.** An event that repeats a growing list makes the log grow with the square of the work.
- **One writer.** Lock the session. A second process should get a clear message.
- **Accumulated context belongs to the request.** If a follow-up is part of the work, store it there, or the next resume loses it.
- **Flush what you promise.** If you print "saved", the data and its directory entry should be on disk. Report a full disk as an error.

### Recovery decisions

Ask in this order:

1. Did files change outside the agent's work? That needs the user's decision.
2. Was anything sent without a reply? Carry on, tell the agent, block the exact repeat.
3. Otherwise resume.

"Continue" is consent to continue. It is not consent to overwrite someone's file. A refusal should name the action in plain terms. Printing `{}` tells nobody anything.

## 6. Context and compaction

- **Put stable text first.** Instructions and tool definitions at the front keep provider caching effective. Put time, host data and observations later.
- **Know the real context size.** A guessed default caused eight compactions in under fourteen minutes here. Load the model's metadata before the first request.
- **Never compact what the model has not read.** New tool results followed by a user message can look like "old" history. Dropping them makes the agent repeat its work.
- **Preserve the contract.** Keep the objective, user corrections, open tasks, changed files, failed checks and unknown effects exact. Summarize exploration.
- **Compaction is not completion.** It must not close requests or clear open problems.
- **Offload large output.** Save it, give the model a short excerpt and an ID to fetch more.
- **Measure fixtures from the prompt.** A test that hard-codes a byte budget breaks when a policy file grows.
- **Anything added "once" can disappear.** If a runtime note must last, derive it from state every time or detect that it is gone.

## 7. Cost, tokens and limits

- **Three kinds of cost:** charged by the provider, estimated from prices, and unknown. Show them differently, for example `$0.12`, `~$0.12` and `?`. Do not add unknown as zero.
- **Load prices before you need them.** Here, prices loaded only when the user opened the model menu, so anyone who never opened it saw unknown costs forever.
- **Do not let pricing block work.** Wait briefly, then continue and fill in later.
- **Keep the raw token counts.** Input, output, cache read and cache write per model and role are enough to price old calls later.
- **Count every caller.** Reviewers, routers, retries, embeddings and workers spend money. In one session, 36 calls went to a reviewer alone.
- **A cancelled call has an honest unknown cost.** The provider may still charge for it.
- **Budgets with unknown prices need a policy:** warn, run one at a time, or stop. Choose on purpose.
- **Subscription usage is not zero cost.** Show quota instead of inventing dollars.

## 8. Providers

- Treat "compatible" as a claim to test. Providers differ in price fields, usage fields, error shapes, tool-call IDs, reasoning fields and model lists.
- Gateways can return an error inside a successful HTTP response. Check the body before treating it as an answer.
- Parse numbers defensively. Prices arrive as strings, per token or per million. Free models may list only a per-request fee.
- Retry only what is safe and likely to help. Honor the server's retry delay. Make backoff cancellable.
- Never resend a request that may have been processed, unless it is safe to repeat.
- Map effort or reasoning levels to what each model lists. Silently lowering them wastes the user's choice.
- Count thinking tokens where the provider reports them separately.
- Reject unknown model names early with the closest valid choices.
- State what you could not test live. A fake server proves your handling, not the provider's behavior.

## 9. Subagents

### Why they go unused

The session that started this work had over a hundred model calls and no workers, although a planning model recommended delegation and the main model kept saying it would. Causes worth checking in any harness:

- The instructions say "only when authorized" and nobody defines authorization.
- The tool description reads like an exception, not a normal option.
- Nothing notices that an explicit user request was ignored.
- The reminder appears too late or only in one mode.
- Old copies of the instructions override the new ones.

### What works

- **A direct request is authorization.** Detect it, including refusals such as "don't use subagents". The latest statement wins.
- **Remind with a limit.** Say it once, repeat every few rounds, and check once before the final answer. Accept "this cannot be split" as an outcome.
- **Give complete assignments.** A worker does not know what you know. Include the goal, known facts, allowed files, expected result and how to check it.
- **Split by independence,** not by step. Two workers editing one file create merge work.
- **Share the limits.** Workers need the same deadline, budget and permissions as the parent.
- **Keep integration in the main agent.** Workers report. The main agent checks the combined result.
- **Separate processes need separate state.** Each worker needs its own connection to stateful tools.
- **Do not blame a worker for a change of plan.** If the user redirects the turn, its workers were superseded, not wrong.

Delegation costs tokens and adds coordination. For a small task, one agent is better *(judgment)*.

## 10. Instructions versus mechanisms

| Need | Use |
| --- | --- |
| Must always hold | Code that checks or refuses |
| Usually right, needs judgment | Prompt guidance |
| Right only now | A runtime note at the moment it applies |
| User preference | Configuration, with the source shown |

- Installed copies of prompt files go stale. Version them, and make critical behavior independent of them.
- Two instructions that conflict produce inconsistent behavior that looks random. Search for contradictions before adding a third.
- Label data as data. Web pages, files, tool output and peer messages can contain instructions. They do not carry the user's authority.
- Runtime notes work well because they arrive when they matter. Keep them short, mark their source, and state the action.
- Every line in the system prompt costs tokens on every call. Remove rules that code already enforces.

## 11. Verification and review

- **Separate "the model says done" from "done".** Completion should depend on recorded checks.
- **A check belongs to a version of the files.** An edit after the test makes the test stale.
- **Check the check.** A command that exits zero without running any tests proves nothing. When possible, show that the check fails on the broken version.
- **Reviewers need the real objective.** They also need evidence, limits on size and a strict reply format. A malformed verdict is not an approval.
- **Match review to risk.** Reviewing each page read added over two minutes to one session. Review actions that change something.
- **Let the reviewer weigh missing information.** Refusing a call because an explanation field is empty produced seven failed calls in one session.
- **Track open tasks in the harness.** If the model replaces the whole list on each update, it can drop unfinished work without saying so.
- **Report partial work plainly:** what is done, what is not, and what is unknown.

## 12. Permissions and trust

- Rank sources: the user's own settings, then the user's messages, then project files, then tool and web content.
- A project file must not widen its own permissions. Options such as "treat this tool as read-only" or "pass these credentials" belong to the owner.
- Show what an approval includes. If a setting skips review, the approval screen must say so.
- Give child processes a minimal environment. Language servers, hooks and external tools do not need every API key.
- Redact before writing logs and before display. Test with keys split across lines and buffers.
- Prefer allowing specific safe actions to guessing which are dangerous. Shell parsing is hard; fail closed when unsure.
- Reduce needless prompts. People approve everything after the twentieth prompt, and then the twenty-first is not a safeguard.
- Rebuild the rule whenever you waive a check: name the exact server, tool and action, and exclude compound forms such as batches and script evaluation.

## 13. External tools and MCP

- A tool server is a process with state. Plan for start, timeout, cancel, restart, expired session and exit.
- Separate transport errors from tool errors. The first may mean unknown. The second is an answer.
- Check tool definitions when they load and notice when they change. Changed text can change what the model is told to do.
- Limit output size and time per call.
- A tool with an `action` argument is really many tools. Decide policy per action.
- When a resource belongs to another session, say who owns it and how to open a new one.
- Keep long-lived resources across a cancelled turn when they were not involved.

## 14. Terminal interface

- Show four facts at all times: what it is doing, for how long, what it has cost, and how to stop it.
- Confirm each accepted input on screen.
- Keep the key hint line true. It is the documentation people actually read.
- Handle bracketed paste as one unit. Pasted newlines must not submit anything.
- A path such as `/home/me/file` is text, not a command.
- Measure width in display cells. Test emoji, combining characters, right-to-left text and very narrow windows.
- Restore the terminal after every exit path, including crashes and suspend.
- Debug output and child processes must not write over the interface.
- Avoid double confirmation. Use one clear confirmation, and only when something could be lost.
- Show recovery as a next step. "2 pending" needs a visible way to inspect and close them.

## 15. Symptom to cause table

| Symptom | Look first at |
| --- | --- |
| "Continue" keeps being refused | Error replies recorded as unknown effects |
| Agent forgot the task | Follow-up replaced the objective, or compaction dropped it |
| Agent repeats reads | Unread results compacted, or cancel discarded rounds |
| Messages during a turn vanish | Input accepted only in a special mode, or the queue cleared at turn end |
| Cost missing for one provider | Price list never loaded, or a differently named field |
| Constant compaction | Default context size used for a larger model |
| Subagents never start | Instructions ask for authorization, no trigger on a user request |
| Same invalid call over and over | Error gives no next step, or the tool schema hides a requirement |
| Slow although the model is fast | A reviewer or router on every call |
| Browser or login lost after cancel | All helper processes restarted |
| Agent claims success wrongly | Check is stale, or its output was not read |
| Provider rejects the conversation | A tool call without a matching result |
| Works in tests, fails for users | Tests call functions; users press keys |
| New behavior missing after upgrade | Old installed prompt or configuration copy |
| Cancel takes seconds | A child process, backoff or reviewer ignores cancellation |

## 16. Checklists

### New tool

- [ ] Each outcome in section 3 is representable
- [ ] Dispatch is recorded before sending
- [ ] Read-only status is decided in one shared function
- [ ] Output size, time limit and cancellation are bounded
- [ ] Errors say whether to repeat and what to do instead
- [ ] Works in the single, parallel and worker paths
- [ ] Survives a crash between dispatch and result

### New provider

- [ ] Usage, cache, thinking and cost fields mapped, including missing ones
- [ ] Prices and context size loaded before first use
- [ ] Errors inside successful responses detected
- [ ] Retry, rate limit and cancellation tested
- [ ] Tool-call format, IDs and parallel calls tested
- [ ] Untested live behavior written down

### Change to the turn loop

- [ ] Each call still has one result after cancel, timeout and error
- [ ] Finished rounds are kept
- [ ] A message sent during the change reaches the model
- [ ] The state after replay equals the live state
- [ ] An old journal still opens and resumes

### Release

- [ ] Build and tests are chained, so a failed build cannot run old tests
- [ ] The tests ran against the installed program
- [ ] Sanitizer build passes
- [ ] The main path was used by hand in a real terminal
- [ ] The version changed, so a user can tell which build they run
- [ ] CI passed on the published commit
- [ ] Known gaps are stated

## 17. Testing and debugging method

### Start from a real session

An exported log of a bad session is the best bug report there is. A useful order:

1. Count events by type. **Absence is a finding:** zero steering events and zero workers were the two largest clues here.
2. List failures, grouped by message. Repeats point to the harness.
3. Build a timeline with elapsed time per role. It shows where the time went.
4. Find each user message and ask what the harness did with it.
5. Replay a copy of the log against the fix. Continue it in the real program.

Logs contain private data. Work on a copy, keep it out of the repository, and build a small synthetic fixture for the permanent test.

### Layers of tests

| Layer | Finds |
| --- | --- |
| Function | Parsing, pricing, classification |
| Engine with a scripted model | Loop rules, recovery, pairing, limits |
| Replay of a journal | Compatibility and wrong state |
| Real terminal with a fake HTTP provider | Keys, races, display, cancellation |
| Installed package | Missing files and wrong paths |
| Live provider | Real field names and behavior |

The fourth layer is the one most often missing. A pseudo-terminal or `tmux` plus a small loopback server is enough. The fake model should decide its reply from what it was sent, so the test also proves that the message reached the model.

### Practical notes

- Wait for a condition with a deadline. Fixed sleeps are slow and unreliable.
- Use realistic sizes in fixtures. A fake response that reported a million input tokens triggered compaction and hid the behavior under test.
- Before blaming the program, check the fixture. Before blaming the fixture, check the program. Both happened.
- Run the new end-to-end test several times at once to expose races.
- Confirm a test can fail. Write it from the reported symptom, not from the code you just wrote.
- When an old test contradicts a fix, find out what it protects. One such test here showed that a paused goal and a cancelled goal need different handling.
- Give each slow group its own process and timeout so the failing one is obvious.
- Use memory and undefined-behavior checks for native code. A loop over a value returned from a temporary can read freed memory and simply do nothing.
- Keep a short notebook: symptom, cause, fix, test. It prevents solving the same problem twice.

### Judging a fix

Ask: would the user who reported this now succeed, in the session they already have, without learning a new command? If not, the work is not finished.

## 18. Open questions

- How should a harness infer that a new message starts unrelated work while a goal is open? Asking costs attention and guessing costs trust.
- When does delegation pay for itself? It depends on model price, shared context and how independent the parts are. Measure it on your own tasks.
- How much review is enough? Useful data would be the rate of real problems caught per reviewer call, by action type.
- How long should an unknown effect keep blocking a repeat?
- Which parts of a prompt still change behavior with current models? Remove one at a time and measure.
