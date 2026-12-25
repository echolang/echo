import EchoKernel
import EchoKernel.Wire

/-
the checker's soundness may rest on the three standard axioms and nothing else: no `sorry`, no
`ofReduceBool`, no axiom of our own
-/
#print axioms EchoKernel.checkLaws_sound
#print axioms EchoKernel.Eval.det
#print axioms EchoKernel.evalTerm_sound
#print axioms EchoKernel.evalClosed_sound
#print axioms EchoKernel.Eval.typed
#print axioms EchoKernel.Program.checkable_interp
#print axioms EchoKernel.Program.sortValue_complete
#print axioms EchoKernel.Law.wellFormed_env
#print axioms EchoKernel.checkEach_sound
#print axioms EchoKernel.checkEach_inst_sound
#print axioms EchoKernel.instance_sound
#print axioms EchoKernel.refutes_sound
#print axioms EchoKernel.witnesses_sound
#print axioms EchoKernel.Progress.steps_eq
#print axioms EchoKernel.rule_bvAtoms
#print axioms EchoKernel.rule_linAtoms
#print axioms EchoKernel.rule_shiftAs
#print axioms EchoKernel.rule_sshrParts
#print axioms EchoKernel.rule_zeroDiv
#print axioms EchoKernel.rule_notNot
#print axioms EchoKernel.cast_widen_cong
#print axioms EchoKernel.readAt_eq_of_range
#print axioms EchoKernel.linRel_eval
#print axioms EchoKernel.rule_sdivParts
#print axioms EchoKernel.linTerm_cong
#print axioms EchoKernel.checkLets_sound
#print axioms EchoKernel.linTree_sound
#print axioms EchoKernel.SeqSound.fact_holds
#print axioms EchoKernel.name_sound
#print axioms EchoKernel.lemma_sound
#print axioms EchoKernel.SeqSound.fact37
#print axioms EchoKernel.SeqSound.fact38
#print axioms EchoKernel.SeqSound.fact39
#print axioms EchoKernel.SeqSound.fact40
#print axioms EchoKernel.SeqSound.fact41
#print axioms EchoKernel.SeqSound.fact42
#print axioms EchoKernel.SeqSound.fact43
#print axioms EchoKernel.SeqSound.fact44
#print axioms EchoKernel.SeqSound.fact45
#print axioms EchoKernel.SeqSound.fact46
#print axioms EchoKernel.rule_iteFalse_not
#print axioms EchoKernel.bvBool_sound
#print axioms EchoKernel.bvForm_sound
#print axioms EchoKernel.Wire.unshare_noRefs
#print axioms EchoKernel.Wire.expand_plain
