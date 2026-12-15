---- MODULE ContextReuse ----
EXTENDS Naturals
\* A compile recorded by an earlier build may describe a source only while the output it wrote is
\* still the file the build uses. An output is <<writer, flags>>: 0 is no file.
VARIABLES output, record, flags, stamp, used
vars == <<output, record, flags, stamp, used>>
None == [stamp |-> 0, flags |-> 0]
Init == output = None /\ record = None /\ flags = 1 /\ stamp = 0 /\ used = 0
Wrapped == /\ stamp < 4 /\ stamp' = stamp + 1
           /\ output' = [stamp |-> stamp', flags |-> flags]
           /\ record' = output' /\ used' = 0 /\ UNCHANGED flags
Bypass == /\ stamp < 4 /\ stamp' = stamp + 1
          /\ output' = [stamp |-> stamp', flags |-> flags]
          /\ used' = 0 /\ UNCHANGED <<record, flags>>
Delete == output' = None /\ used' = 0 /\ UNCHANGED <<record, flags, stamp>>
EditFlags == flags' = 3 - flags /\ used' = 0 /\ UNCHANGED <<output, record, stamp>>
Reuse == /\ record # None /\ output.stamp = record.stamp
         /\ used' = record.flags /\ UNCHANGED <<output, record, flags, stamp>>
Next == Wrapped \/ Bypass \/ Delete \/ EditFlags \/ Reuse
\* What is reused are the flags the present output was compiled with
Safe == used # 0 => output # None /\ used = output.flags
====
