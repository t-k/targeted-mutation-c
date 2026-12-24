---- MODULE SignalGate ----
(* Whether a mutant may run is decided when the campaign begins. Until it runs, its text may change: the build
   or the tests write the source, or `git show` fails for the old text of a pr-revert mutant and works later.
   The text that runs is one of three: the one tmt-cc instruments (a probe build), the one rewritten in a copy
   of the project (source replay), the old one put back (pr-revert). The build of a copy may write its text once
   more before it is compiled, and put the old one back after that. *)
EXTENDS Naturals
CONSTANTS RecheckCopy,    \* source_may_run before the mutant is written: saves the build, the two below find the same
          RecheckCompile, \* replay_target_may_run of tmt_cc.c: the wrapper looks as it compiles
          RecheckBuilt,   \* source_may_run after the build, for a compiler that is not run as $CC
          RecordCompiled, \* record_signal_source of tmt_cc.c, read after the build
          MissingRefused, \* a source with no whole record counts as one that sends signals
          FailClosed      \* a text that cannot be checked counts as one that sends signals
VARIABLES phase, kind, allowed, wrapped, sends, checkable, record, refused, builtSends, ran, clean

vars == <<phase, kind, allowed, wrapped, sends, checkable, record, refused, builtSends, ran, clean>>
Looks == IF checkable THEN sends ELSE FailClosed   \* the answer of tmt_text_signal_call

\* wrapped: whether the build of the copy runs $CC. clean: no text sent signals or was beyond checking so far
Init == /\ phase = "scan"
        /\ kind \in {"probe", "copy", "revert"}
        /\ allowed \in BOOLEAN /\ wrapped \in BOOLEAN /\ sends \in BOOLEAN /\ checkable \in BOOLEAN
        /\ record = "none" /\ refused = FALSE /\ builtSends = FALSE /\ ran = FALSE
        /\ clean = (~sends /\ checkable)

(* The text of a file may change, and a failure to check it come and go, before each step but the last. The old
   text of Git stays what it is until it is put back. A compiler that is not run as $CC leaves no trace: a build
   that uses one, and puts the old text back after it, is not seen (a limit README.md names) *)
Change == /\ phase \in {"scan", "build", "baseline", "ready", "compile", "built"}
          /\ phase = "built" => wrapped
          /\ sends' \in (IF kind = "revert" /\ phase \notin {"compile", "built"} THEN {sends} ELSE BOOLEAN)
          /\ checkable' \in BOOLEAN
          /\ clean' = (clean /\ ~sends' /\ checkable')
          /\ UNCHANGED <<phase, kind, allowed, wrapped, record, refused, builtSends, ran>>

Scan == /\ phase = "scan"
        /\ refused' = (~allowed /\ Looks)
        /\ phase' = "build"
        /\ UNCHANGED <<kind, allowed, wrapped, sends, checkable, record, builtSends, ran, clean>>

\* tmt-cc looks at the text it has read to instrument it: the probe holds that text from here on
Build == /\ phase = "build" /\ kind = "probe"
         /\ record' = IF ~RecordCompiled THEN "none" ELSE IF ~checkable THEN "unknown" ELSE IF sends THEN "sends" ELSE "nothing"
         /\ builtSends' = sends
         /\ phase' = "baseline"
         /\ UNCHANGED <<kind, allowed, wrapped, sends, checkable, refused, ran, clean>>
SkipBuild == /\ phase = "build" /\ kind # "probe"
             /\ phase' = "baseline"
             /\ UNCHANGED <<kind, allowed, wrapped, sends, checkable, record, refused, builtSends, ran, clean>>

\* A step of the build removes the record, or cuts it short
Lose == /\ phase = "baseline" /\ kind = "probe" /\ record # "none"
        /\ record' = "none" /\ clean' = FALSE
        /\ UNCHANGED <<phase, kind, allowed, wrapped, sends, checkable, refused, builtSends, ran>>

Recorded == \/ record = "sends"
            \/ record = "unknown" /\ FailClosed
            \/ record = "none" /\ MissingRefused
Baseline == /\ phase = "baseline"
            /\ refused' = (refused \/ (~allowed /\ kind = "probe" /\ Recorded))
            /\ phase' = "ready"
            /\ UNCHANGED <<kind, allowed, wrapped, sends, checkable, record, builtSends, ran, clean>>

End(runs) == phase' = "done" /\ ran' = runs
RunProbe == /\ phase = "ready" /\ kind = "probe"
            /\ End(~refused)
            /\ UNCHANGED <<kind, allowed, wrapped, sends, checkable, record, refused, builtSends, clean>>
Rebuild == /\ phase = "ready" /\ kind # "probe"
           /\ IF refused \/ (~allowed /\ RecheckCopy /\ Looks) THEN End(FALSE) ELSE phase' = "compile" /\ ran' = ran
           /\ UNCHANGED <<kind, allowed, wrapped, sends, checkable, record, refused, builtSends, clean>>
Compile == /\ phase = "compile"
           /\ IF wrapped /\ ~allowed /\ RecheckCompile /\ Looks THEN End(FALSE) ELSE phase' = "built" /\ ran' = ran
           /\ builtSends' = sends
           /\ UNCHANGED <<kind, allowed, wrapped, sends, checkable, record, refused, clean>>
Test == /\ phase = "built"
        /\ End(~(~allowed /\ RecheckBuilt /\ Looks))
        /\ UNCHANGED <<kind, allowed, wrapped, sends, checkable, record, refused, builtSends, clean>>

Next == Change \/ Scan \/ Build \/ SkipBuild \/ Lose \/ Baseline \/ RunProbe \/ Rebuild \/ Compile \/ Test
Spec == Init /\ [][Next]_vars

NoSignalWithoutLeave == (ran /\ builtSends) => allowed
\* The gate holds nothing back with --allow-signal-code, nor when there was never anything to hold back
LeaveIsEnough == (phase = "done" /\ allowed) => ran
CleanRuns == (phase = "done" /\ clean) => ran
====
