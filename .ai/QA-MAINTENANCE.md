# Keeping `docs/qa.md` up to date (instructions for AI sessions)

`docs/qa.md` is the checklist people run before a pull request. It only stays useful if every problem that cost real testing time ends up in it as a test. If you are an AI session working
on this repository, follow this file whenever a problem comes up.

## When to add a test

Add (or extend) a test in `docs/qa.md` when **any** of these happened in the session:

* The user had to test the same thing **more than once** to confirm a fix (two or more rounds of "try it again").
* A bug came back after a later change (a regression), even if it was fixed the same day.
* A problem was only found by playing the game, not by compiling or reading the code.
* A crash, freeze, wrong visual or wrong behavior was reported by the user and the fix was not obvious.
* The user said a step was easy to forget ("it works now, but ...", "I only noticed when ...").
* A guess about the cause was wrong and cost a round (write down what the real cause was, so the next person does not repeat the guess).

Do **not** add: one-off typos, build problems on one machine, or things the compiler or a unit test already catches.

## How to add it

1. **Read `docs/qa.md` completely first.** Check whether the case already has a test; extend that one instead of adding a near-duplicate.
2. **Put the test in the section it belongs to** (smoke, hot reload, crash regression, Surface Map UI, scanner buttons, controller, settings, squares / performance, packaging, hygiene). Add a new numbered section only if nothing fits, and then also add it to the table at the top ("You changed ... run sections").
3. **Write it so someone who has never seen this conversation can run it:** the exact steps, then the **expected result** ("the label reads HIDE RESOURCES at once"), then how to tell it failed. Prefer measurable results (a log line, a number, "exactly one copy") over "looks fine".
4. **End the section's "Seen before:" line with the new symptom,** in the words the user would use ("buttons only appeared after the mouse moved"). Keep to one sentence per symptom.
5. **Add a row to "Known failure modes at a glance"** (what you see -> where to look first). The "where to look" must be a file, a function, a log line or a document, not "investigate".
6. If the root cause taught something about *how to write the code* (not just what to test), put that in the right design document (`.ai/NOTES.md`, `.ai/SCALEFORM.md`, `.ai/PORTABILITY.md`) and add a review point to the "Code review points" list in docs/qa.md instead of copying the whole explanation.
7. Keep it short: a test is a few lines. If it needs a page, it belongs in a design document and docs/qa.md links to it by file name.

## Style

* Same style as the rest of the file: numbered steps or bullets, bold for the thing to check, plain words. American spelling.
* No personal data: no email addresses, user names, local folder paths beyond the standard `Documents\My Games\Starfield\...` locations. No screenshots or game files.
* Do not delete an existing test because it seems obvious or the bug "will not come back". Remove or reword one only if the feature it tests was removed, and say so in the commit message.
* Do not weaken a pass criterion to make a change pass.
* If a test cannot be run by most contributors (needs a DualSense, Game Pass, a specific hardware), still add it, marked "not testable by most people: say so in the PR instead".

## Template for a new test

```
* **<short name of the thing>:** <steps>. <Expected result>.
```

and for the end of the section:

```
Seen before: <symptom in the user's words>; <next symptom>.
```

and the table row:

```
| <what you see> | <file / function / log line / document to look at first> |
```

Example (a real one): for a hint button whose text reverted to the game's own text after a few seconds:

```
* **Texts survive refreshes:** open the Surface Map, wait 10 seconds, change planet. The label and the key cap are still ours (not "SCAN [R]").

Seen before: the button text reverting to "SCAN [R]".

| Our text reverts to the game's ("SCAN [R]") | the periodic text refresh (`kTextRefreshMs`) is not running |
```

## Committing

* Make the change on a **docs branch** (for example `docs/qa-<topic>`) from `main`, or as part of the pull request that fixed the problem when the test belongs to that change. Never commit to `main` directly.
* Commit message: say which test was added and which problem it covers.
* Commit and push only when the user has asked for it; **never push to `main`** (a push to `main` runs the release workflow).
* Tell the user in one or two lines what was added and where, so they can check it.
