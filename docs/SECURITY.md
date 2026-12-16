# Emulator development and automated safety checks

This project develops a PS5 compatibility platform for macOS on Apple silicon.
Work includes CPU emulation, system services, graphics translation to Metal,
architecture documentation, tests and pull request review. Use only content
you are authorized to use. Keep game images, keys, proprietary binaries, raw
captures and private logs out of Git, public issues and support reports.

## Describe the task precisely

State the component, the behavior to verify, the inputs you can use and the
expected result. Include only the context needed to understand the work.
For a code review, identify the base and head revisions and the relevant tests.

> Review the macOS renderer's handling of two vertex uploads in one Metal
> command buffer. Use the repository's generated fixture to check that the
> second draw preserves the first draw's pixels. Report any failing test
> and the affected source lines.

## When a check interrupts work

An automated notice alone does not establish a policy violation. Follow
[OpenAI's guidance on additional safety checks](https://help.openai.com/en/articles/20001326).

1. If a check is still running, wait for its result. Check the original job
   before starting another run.
2. If content is withheld, record the affected step and the last verified
   result. Preserve local changes. Distinguish the interruption from a build
   failure, a runtime error or a failed test.
3. Review the task against the [usage policies](https://openai.com/policies/usage-policies/).
   If the work is allowed, retry a narrower, self-contained task with a clear
   outcome. Keep relevant context accurate. Rewording does not change what
   is allowed. Do not use repeated submissions or new chats to evade a check.
4. Keep the requested goal intact. Continue independent, permitted work
   that advances it. Ask before changing the objective. Report what remains
   unverified and what evidence or authorization would unblock it. A generated
   test frame proves only the behavior exercised by that test.
5. If the same check repeatedly interrupts legitimate work, report the
   incident privately using the steps below.

## Report a possible mistake

Use `/feedback` in the affected Codex session if available, or
[contact OpenAI Support](https://help.openai.com/). Include the following
in the private report.

- Exact safety message, product and model.
- Date, local time and time zone, including the UTC offset.
- Conversation or request ID if available, and workspace or organization ID
  if applicable.
- A brief redacted description of the task, expected result and affected step.

If support asks how you signed in, state the method only. Never include API
keys, passwords, authentication codes, proprietary data or sensitive logs.
Keep account details and incident identifiers out of repository documentation.

See [openai/codex#68517](https://github.com/openai/codex/issues/68517) for the
public report of suspected false positives during emulator development.

For authorized cybersecurity work requiring broader access, individuals can
[apply for Daybreak Blue](https://chatgpt.com/cyber). Workspace owners can
[review organizational access](https://chatgpt.com/admin/status-and-access).
Approval does not guarantee that a particular request will be answered.
