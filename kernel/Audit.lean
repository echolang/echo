import EchoKernel

/-
the checker's soundness may rest on the three standard axioms and nothing else: no `sorry`, no
`ofReduceBool`, no axiom of our own
-/
#print axioms EchoKernel.checkLaws_sound
#print axioms EchoKernel.Eval.det
#print axioms EchoKernel.evalTerm_sound
#print axioms EchoKernel.Eval.typed
#print axioms EchoKernel.checkEach_sound
#print axioms EchoKernel.refutes_sound
#print axioms EchoKernel.witnesses_sound
#print axioms EchoKernel.Progress.steps_eq
#print axioms EchoKernel.rule_bvAtoms
#print axioms EchoKernel.rule_linAtoms
