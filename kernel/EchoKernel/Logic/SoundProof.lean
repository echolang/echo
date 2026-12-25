import EchoKernel.Logic.SoundDeriv
import EchoKernel.Logic.SoundSeq

/-
a checked proof closes its sequent. the one rule with real content is the split: it is an induction
on the size of the split variable's value, and the lemma each recursive field is handed is the
sequent itself at that smaller value. nothing about termination is asked, because values are finite
trees whatever the functions do
-/

namespace EchoKernel

variable {P : Program} {I : Interp}

def SeqSound (P : Program) (I : Interp) (locals : List Sequent) (s : Sequent) : Prop :=
  ∀ ρ : Env, Env.wellSorted P ρ s.vars → (∀ L ∈ locals, L.HoldsAt P I ρ) →
    (∀ h ∈ s.hyps, h.holds P I ρ) → s.goal.holds P I ρ

theorem bind_at : ∀ {fs : List Nat} {vs : List Value} {j f : Nat} {v : Value},
    fs.Nodup → fs[j]? = some f → vs[j]? = some v → Env.bind fs vs f = v
  | [], _, _, _, _, _, hf, _ => by simp at hf
  | _ :: _, [], _, _, _, _, _, hv => by simp at hv
  | a :: fs, w :: vs, j, f, v, hnd, hf, hv => by
    simp only [List.nodup_cons] at hnd
    cases j with
    | zero =>
      simp at hf hv; subst hf; subst hv
      simp [Env.bind, List.lookup]
    | succ j =>
      simp at hf hv
      have hne : f ≠ a := fun h => hnd.1 (h ▸ List.mem_of_getElem? hf)
      have hb := bind_at hnd.2 hf hv
      simp only [Env.bind, List.zip_cons_cons, List.lookup] at hb ⊢
      have : (f == a) = false := by simpa using hne
      simp only [this]; exact hb

theorem evalList_fieldVars {ρ : Env} {stk : Stack} :
    ∀ {fs : List Nat} {tys : List Ty} {vs : List Value}, fs.length = tys.length → fs.length = vs.length →
      (∀ (j f : Nat) (v : Value), fs[j]? = some f → vs[j]? = some v → ρ f = v) →
      EvalList P I ρ stk (fieldVars fs tys) vs
  | [], [], [], _, _, _ => by simp [fieldVars]; exact .nil
  | f :: fs, ty :: tys, v :: vs, h₁, h₂, h => by
    simp only [fieldVars, List.zip_cons_cons, List.map_cons]
    refine .cons (by rw [← h 0 f v rfl rfl]; exact .var) ?_
    exact evalList_fieldVars (by simpa using h₁) (by simpa using h₂)
      (fun j f' v' hf hv => h (j + 1) f' v' (by simpa using hf) (by simpa using hv))
  | [], _ :: _, _, h₁, _, _ => by simp at h₁
  | _ :: _, [], _, h₁, _, _ => by simp at h₁
  | [], _, _ :: _, _, h₂, _ => by simp at h₂
  | _ :: _, _, [], _, h₂, _ => by simp at h₂

theorem hasTy_data {v : Value} {d : Nat} {D : Datatype} (h : Value.hasTy P v (.data d) = true)
    (hD : P.datatypes[d]? = some D) :
    ∃ c vs C, v = .data c vs ∧ D.ctors[c]? = some C ∧ Value.allHaveTy P vs C.fields = true := by
  cases v with
  | data c vs =>
    simp only [Value.hasTy, Program.ctorFields?, hD] at h
    cases hC : D.ctors[c]? with
    | none => simp [Option.bind, hC] at h
    | some C => simp [Option.bind, hC] at h; exact ⟨c, vs, C, rfl, hC, h⟩
  | bool _ => simp [Value.hasTy] at h
  | int _ => simp [Value.hasTy] at h

theorem sizeOf_field {v : Value} {c : Nat} {vs : List Value} (h : v ∈ vs) :
    sizeOf v < sizeOf (Value.data c vs) := by
  rw [Value.data.sizeOf_spec]
  have := List.sizeOf_lt_of_mem h
  omega

-- a lemma none of whose free variables changed still holds
theorem Sequent.holdsAt_frame {L : Sequent} {bad : Nat → Bool} {ρ ρ' : Env}
    (hu : L.untouched bad = true) (hag : ∀ i, bad i = false → ρ i = ρ' i) (h : L.HoldsAt P I ρ) :
    L.HoldsAt P I ρ' := by
  intro vals hws hhyps
  have hagree : ∀ i, ((namesOf L.vars).contains i || !bad i) = true →
      override ρ' (L.vars.map (·.1)) vals i = override ρ (L.vars.map (·.1)) vals i := by
    intro i hi
    simp only [override]
    split
    · rfl
    · rename_i hc
      simp only [namesOf] at hi
      simp only [hc, Bool.false_or, Bool.not_eq_true'] at hi
      exact (hag i hi).symm
  have hall := List.all_eq_true.mp hu
  have hws' : Env.wellSorted P (override ρ (L.vars.map (·.1)) vals) L.vars := by
    intro q hq
    have hc : (L.vars.map (·.1)).contains q.1 = true := by simp; exact ⟨q.2, hq⟩
    have := hws q hq
    simp only [override, hc, ite_true] at this ⊢
    exact this
  have hgoal := h vals hws' (fun a ha =>
    (Atom.holds_frame hagree (hall a (List.mem_cons_of_mem _ ha))).mp (hhyps a ha))
  exact (Atom.holds_frame hagree (hall _ (List.mem_cons_self ..))).mpr hgoal

theorem split_sound {locals : List Sequent} {s : Sequent} {x d : Nat} {D : Datatype}
    {gen : List Nat} {fresh : List (List Nat)}
    (hx : s.vars.lookup x = some (.data d)) (hD : P.datatypes[d]? = some D)
    (hnd : (namesOf s.vars).Nodup) (hfnd : fresh.flatten.Nodup)
    (hfout : ∀ f ∈ fresh.flatten, (namesOf s.vars).contains f = false)
    (hatoms : ∀ A ∈ s.atoms, A.varsIn (namesOf s.vars).contains = true)
    (hcase : ∀ c C, D.ctors[c]? = some C → ∃ fs, fresh[c]? = some fs ∧ fs.length = C.fields.length ∧
      SeqSound P I
        (locals.filter (·.untouched (fun i => i == x || gen.contains i || fresh.flatten.contains i)) ++
          (splitCase s x d c gen fs C.fields).2)
        (splitCase s x d c gen fs C.fields).1) :
    SeqSound P I locals s := by
  intro ρ hρ hl hh
  let names := namesOf s.vars
  have hxmem : (x, Ty.data d) ∈ s.vars := mem_of_lookup hx
  have hatom : ∀ A ∈ s.atoms, ∀ {ρa ρb : Env}, (∀ i, names.contains i = true → ρa i = ρb i) →
      (A.holds P I ρa ↔ A.holds P I ρb) := fun A hA _ _ hag => Atom.holds_frame hag (hatoms A hA)
  have main : ∀ n (ρ' : Env), (∀ i, (i == x || gen.contains i) = false → ρ' i = ρ i) →
      sizeOf (ρ' x) < n → Env.wellSorted P ρ' s.vars → (∀ h ∈ s.hyps, h.holds P I ρ') →
        s.goal.holds P I ρ' := by
    intro n
    induction n with
    | zero => intro ρ' _ hlt; exact absurd hlt (Nat.not_lt_zero _)
    | succ n ih =>
      intro ρ' hag hsize hρ' hh'
      obtain ⟨c, vs, C, hvx, hC, hvs⟩ := hasTy_data (hρ' _ hxmem) hD
      obtain ⟨fs, hfs, hlen, hsound⟩ := hcase c C hC
      have hvlen : vs.length = C.fields.length := Value.allHaveTy_length hvs
      have hfsub : fs.Sublist fresh.flatten := List.sublist_flatten_of_mem (List.mem_of_getElem? hfs)
      have hfsnd : fs.Nodup := hfnd.sublist hfsub
      have hfs_out : ∀ f ∈ fs, names.contains f = false := fun f hf => hfout f (hfsub.subset hf)
      let ρ1 := override ρ' fs (Env.bind fs vs)
      have hρ1_names : ∀ i, names.contains i = true → ρ1 i = ρ' i := by
        intro i hi
        have : fs.contains i = false := by
          cases hc : fs.contains i with
          | false => rfl
          | true => rw [hfs_out i (List.elem_iff.mp hc)] at hi; cases hi
        simp only [ρ1, override, this]; rfl
      have hρ1_fs : ∀ (j f : Nat) (v : Value), fs[j]? = some f → vs[j]? = some v → ρ1 f = v := by
        intro j f v hf hv
        have : fs.contains f = true := List.elem_iff.mpr (List.mem_of_getElem? hf)
        simp only [ρ1, override, this, ite_true]
        exact bind_at hfsnd hf hv
      have hval : ∀ stk, Eval P I ρ1 stk (.ctor d c (fieldVars fs C.fields)) (.data c vs) :=
        fun _ => .ctor (evalList_fieldVars hlen (by omega) hρ1_fs)
      -- the case's atoms at ρ1 are the sequent's atoms at ρ'
      have hcaseAtom : ∀ A ∈ s.atoms,
          ((A.subst (single x (.ctor d c (fieldVars fs C.fields)))).holds P I ρ1 ↔ A.holds P I ρ') := by
        intro A hA
        let ρ5 : Env := fun i => if i = x then .data c vs else ρ1 i
        have hσ : ∀ i t, single x (.ctor d c (fieldVars fs C.fields)) i = some t →
            ∀ stk, Eval P I ρ1 stk t (ρ5 i) := by
          intro i t hi stk
          simp only [single] at hi
          split at hi
          · rename_i hix; cases hi; simp only [ρ5, hix, ite_true]; exact hval stk
          · cases hi
        have hn : ∀ i, single x (.ctor d c (fieldVars fs C.fields)) i = none → ρ5 i = ρ1 i := by
          intro i hi
          simp only [single] at hi
          split at hi
          · cases hi
          · rename_i hix; simp only [ρ5, hix, ite_false]
        rw [Atom.holds_subst hσ hn]
        exact hatom A hA (fun i hi => by
          simp only [ρ5]
          split
          · rename_i hix; subst hix; exact hvx.symm
          · exact hρ1_names i hi)
      have hgoal := hsound ρ1 ?sorted ?lemmas ?hyps
      · exact (hcaseAtom s.goal (List.mem_cons_self ..)).mp hgoal
      case sorted =>
        intro q hq
        simp only [splitCase, Sequent.subst, List.mem_append, List.mem_filter, bne_iff_ne, ne_eq] at hq
        rcases hq with ⟨hq, hqx⟩ | hq
        · have hc : names.contains q.1 = true := by simp [names, namesOf]; exact ⟨q.2, hq⟩
          rw [hρ1_names _ hc]; exact hρ' q hq
        · obtain ⟨j, hj⟩ := List.mem_iff_getElem?.mp hq
          have ⟨hfj, htj⟩ := List.getElem?_zip_eq_some.mp hj
          have hjlt : j < vs.length := by
            have := (List.getElem?_eq_some_iff.mp htj).1; omega
          rw [hρ1_fs j q.1 vs[j] hfj (List.getElem?_eq_getElem hjlt)]
          exact Value.allHaveTy_get hvs (List.getElem?_eq_getElem hjlt) htj
      case hyps =>
        intro h hm
        simp only [splitCase, Sequent.subst, List.mem_map] at hm
        obtain ⟨h', hm', rfl⟩ := hm
        exact (hcaseAtom h' (List.mem_cons_of_mem _ hm')).mpr (hh' h' hm')
      case lemmas =>
        intro L hL
        rcases List.mem_append.mp hL with hL | hL
        · -- a local lemma the split does not reach
          have ⟨hLmem, hLu⟩ := List.mem_filter.mp hL
          refine Sequent.holdsAt_frame hLu ?_ (hl L hLmem)
          intro i hbad
          simp only [Bool.or_eq_false_iff] at hbad
          have hnotfs : fs.contains i = false := by
            cases hc : fs.contains i with
            | false => rfl
            | true =>
              have : fresh.flatten.contains i = true :=
                List.elem_iff.mpr (hfsub.subset (List.elem_iff.mp hc))
              rw [this] at hbad; cases hbad.2
          have hρ1i : ρ1 i = ρ' i := by simp only [ρ1, override, hnotfs]; rfl
          rw [hρ1i, hag i (by rw [hbad.1.1, hbad.1.2]; rfl)]
        · -- the sequent itself at a recursive field
          simp only [splitCase, List.mem_filterMap] at hL
          obtain ⟨⟨f, ty⟩, hmem, hLeq⟩ := hL
          split at hLeq
          · rename_i hty
            cases hLeq
            obtain ⟨j, hj⟩ := List.mem_iff_getElem?.mp hmem
            have ⟨hfj, htj⟩ := List.getElem?_zip_eq_some.mp hj
            simp only at hfj htj
            have hjlt : j < vs.length := by
              have := (List.getElem?_eq_some_iff.mp htj).1; omega
            let vj := vs[j]
            have hvj : vs[j]? = some vj := List.getElem?_eq_getElem hjlt
            have hρ1f : ρ1 f = vj := hρ1_fs j f vj hfj hvj
            have hvjty : Value.hasTy P vj (.data d) = true := by
              rw [← hty]; exact Value.allHaveTy_get hvs hvj htj
            let genVars := s.vars.filter (fun v => gen.contains v.1)
            let gn := genVars.map (·.1)
            have hgn : ∀ i, gn.contains i = true → gen.contains i = true ∧ names.contains i = true := by
              intro i hi
              simp only [gn, genVars, List.contains_iff_mem, List.mem_map, List.mem_filter] at hi
              obtain ⟨⟨i', τ'⟩, ⟨hmem', hg⟩, rfl⟩ := hi
              exact ⟨by simpa using hg, by simp [names, namesOf]; exact ⟨τ', hmem'⟩⟩
            have hfgn : gn.contains f = false := by
              cases hc : gn.contains f with
              | false => rfl
              | true =>
                have := (hgn f hc).2
                rw [hfs_out f (List.mem_of_getElem? hfj)] at this; cases this
            intro vals hws hhyps
            let ρ2 := override ρ1 gn vals
            let ρ3 : Env := fun i => if i = x then ρ2 f else ρ2 i
            let ρ4 : Env := fun i => if i = x then vj else if gn.contains i then vals i else ρ' i
            have hσ : ∀ i t, single x (.var f ty) i = some t → ∀ stk, Eval P I ρ2 stk t (ρ3 i) := by
              intro i t hi stk
              simp only [single] at hi
              split at hi
              · rename_i hix; cases hi; simp only [ρ3, hix, ite_true]; exact .var
              · cases hi
            have hn : ∀ i, single x (.var f ty) i = none → ρ3 i = ρ2 i := by
              intro i hi
              simp only [single] at hi
              split at hi
              · cases hi
              · rename_i hix; simp only [ρ3, hix, ite_false]
            have hρ2f : ρ2 f = vj := by simp only [ρ2, override, hfgn]; exact hρ1f
            have h34 : ∀ i, names.contains i = true → ρ3 i = ρ4 i := by
              intro i hi
              simp only [ρ3, ρ4]
              split
              · exact hρ2f
              · simp only [ρ2, override]
                split
                · rfl
                · exact hρ1_names i hi
            have hgoal := ih ρ4 ?agree ?size ?sorted4 ?hyps4
            · exact (Atom.holds_subst hσ hn).mpr
                ((hatom s.goal (List.mem_cons_self ..) h34).mpr hgoal)
            case agree =>
              intro i hi
              simp only [Bool.or_eq_false_iff, beq_eq_false_iff_ne, ne_eq] at hi
              have hgi : gn.contains i = false := by
                cases hc : gn.contains i with
                | false => rfl
                | true => rw [(hgn i hc).1] at hi; cases hi.2
              simp only [ρ4, hi.1, ite_false, hgi]
              exact hag i (by rw [beq_eq_false_iff_ne.mpr hi.1, hi.2]; rfl)
            case size =>
              simp only [ρ4, ite_true]
              have h2 : sizeOf vj < sizeOf (Value.data c vs) := sizeOf_field (List.getElem_mem hjlt)
              rw [hvx] at hsize
              omega
            case sorted4 =>
              intro q hq
              simp only [ρ4]
              split
              · rename_i hqx
                have hl1 := lookup_of_mem_nodup hnd hq
                rw [hqx, hx] at hl1
                rw [← Option.some.inj hl1]
                exact hvjty
              · split
                · rename_i hqx hqg
                  have hqgen := (hgn q.1 hqg).1
                  have hmemg : q ∈ genVars := List.mem_filter.mpr ⟨hq, hqgen⟩
                  have this : Value.hasTy P (override ρ1 gn vals q.1) q.2 = true := hws q hmemg
                  rw [override_self hqg] at this
                  exact this
                · exact hρ' q hq
            case hyps4 =>
              intro h hm
              have hsub := hhyps (h.subst (single x (.var f ty)))
                (by simp only [Sequent.subst]; exact List.mem_map.mpr ⟨h, hm, rfl⟩)
              exact (hatom h (List.mem_cons_of_mem _ hm) h34).mp ((Atom.holds_subst hσ hn).mp hsub)
          · cases hLeq
  exact main (sizeOf (ρ x) + 1) ρ (fun _ _ => rfl) (Nat.lt_succ_self _) hρ hh

theorem bits_ult {w a b : Nat} (ha : a < 2 ^ w) (hb : b < 2 ^ w) (h : Bits.lt false w a b = true) : a < b := by
  simp only [Bits.lt, Bits.bv, Bool.false_eq_true, ite_false, BitVec.ult, BitVec.toNat_ofNat,
    Nat.mod_eq_of_lt ha, Nat.mod_eq_of_lt hb, decide_eq_true_eq] at h
  exact h

/-
induction on a measure: an induction on the Nat a value of `m` has. `k` holds it, so the lemma the
body gets can compare the measure at other arguments with the one here
-/
theorem induct_sound (hP : P.wellTyped = true) (hI : I.WellTyped P)
    {locals : List Sequent} {s : Sequent} {m : Term} {k w : Nat} {gen : List Nat}
    (hty : typeOf P (paramCtx s.vars) [] m = some (.int w false))
    (hk : (namesOf s.vars).contains k = false)
    (hm : m.varsIn (namesOf s.vars).contains = true)
    (hatoms : ∀ A ∈ s.atoms, A.varsIn (namesOf s.vars).contains = true)
    (hdef : ∀ ρ, Env.wellSorted P ρ s.vars →
      (∀ L ∈ locals.filter (·.untouched (fun i => i == k || gen.contains i)), L.HoldsAt P I ρ) →
      (∀ h ∈ s.hyps, h.holds P I ρ) → ∃ v, Eval P I ρ [] m v)
    (hbody : SeqSound P I (locals.filter (·.untouched (fun i => i == k || gen.contains i)) ++
        [inductHyp s m k (.int w false) gen]) (inductBody s m k (.int w false))) :
    SeqSound P I locals s := by
  intro ρ hρ hl hh
  let names := namesOf s.vars
  let bad := fun i => i == k || gen.contains i
  have hkept : ∀ {ρ' : Env}, (∀ i, bad i = false → ρ i = ρ' i) →
      ∀ L ∈ locals.filter (·.untouched bad), L.HoldsAt P I ρ' := by
    intro ρ' hag L hL
    have ⟨hLm, hLu⟩ := List.mem_filter.mp hL
    exact Sequent.holdsAt_frame hLu hag (hl L hLm)
  have hatom : ∀ A ∈ s.atoms, ∀ {ρa ρb : Env}, (∀ i, names.contains i = true → ρa i = ρb i) →
      (A.holds P I ρa ↔ A.holds P I ρb) := fun A hA _ _ hag => Atom.holds_frame hag (hatoms A hA)
  have hknot : ∀ i, names.contains i = true → i ≠ k := by
    intro i hi hik; subst hik; rw [hk] at hi; cases hi
  have main : ∀ n (ρ' : Env), (∀ i, bad i = false → ρ i = ρ' i) → Env.wellSorted P ρ' s.vars →
      (∀ h ∈ s.hyps, h.holds P I ρ') → (∃ b, Eval P I ρ' [] m (.int b) ∧ b < n) →
        s.goal.holds P I ρ' := by
    intro n
    induction n with
    | zero => intro _ _ _ _ ⟨_, _, hb⟩; exact absurd hb (Nat.not_lt_zero _)
    | succ n ih =>
      intro ρ' hag hρ' hh' ⟨b, hb, hbn⟩
      let ρ1 : Env := fun i => if i = k then .int b else ρ' i
      have h1 : ∀ i, names.contains i = true → ρ1 i = ρ' i := by
        intro i hi; simp only [ρ1, hknot i hi, ite_false]
      have hb1 : Eval P I ρ1 [] m (.int b) := Eval.frame (fun i hi => (h1 i hi).symm) hm hb
      have hbw : b < 2 ^ w := by
        have := Eval.typed hP hI hb (Env.typed_of_wellSorted hρ') Stack.typed_nil hty
        simpa [Value.hasTy] using this
      have hk1 : ρ1 k = .int b := by simp [ρ1]
      have hgoal := hbody ρ1 ?sorted ?lemmas ?hyps
      · exact (hatom s.goal (List.mem_cons_self ..) h1).mp hgoal
      case sorted =>
        intro q hq
        simp only [inductBody, List.mem_append, List.mem_singleton] at hq
        rcases hq with hq | rfl
        · have hc : names.contains q.1 = true := by simp [names, namesOf]; exact ⟨q.2, hq⟩
          rw [h1 _ hc]; exact hρ' q hq
        · simp only [hk1, Value.hasTy, decide_eq_true_eq]; exact hbw
      case hyps =>
        intro h hm'
        simp only [inductBody, List.mem_append, List.mem_singleton] at hm'
        rcases hm' with hm' | rfl
        · exact (hatom h (List.mem_cons_of_mem _ hm') h1).mpr (hh' h hm')
        · apply Atom.truth_holds.mpr
          have hv : Eval P I ρ1 [] (.var k (.int w false)) (.int b) := hk1 ▸ .var
          exact .bin hv hb1 (by simp [applyBin])
      case lemmas =>
        intro L hL
        rcases List.mem_append.mp hL with hL | hL
        · refine hkept (fun i hi => ?_) L hL
          have hik : i ≠ k := by
            intro e; subst e; simp [bad] at hi
          simp only [ρ1, hik, ite_false]; exact hag i hi
        · rw [List.mem_singleton] at hL; subst hL
          intro vals hws hhyps
          let gv := s.vars.filter (fun v => gen.contains v.1)
          let gn := gv.map (·.1)
          let ρ2 := override ρ1 gn vals
          have hgn : ∀ i, gn.contains i = true → gen.contains i = true ∧ names.contains i = true := by
            intro i hi
            simp only [gn, gv, List.contains_iff_mem, List.mem_map, List.mem_filter] at hi
            obtain ⟨⟨i', τ'⟩, ⟨hmem', hg⟩, rfl⟩ := hi
            exact ⟨by simpa using hg, by simp [names, namesOf]; exact ⟨τ', hmem'⟩⟩
          have hgnk : gn.contains k = false := by
            cases hc : gn.contains k with
            | false => rfl
            | true => exact absurd rfl (hknot k (hgn k hc).2)
          have h2out : ∀ i, gn.contains i = false → ρ2 i = ρ1 i := by
            intro i hi; simp only [ρ2, override, hi]; rfl
          have hρ2 : Env.wellSorted P ρ2 s.vars := by
            intro q hq
            cases hc : gn.contains q.1 with
            | true =>
              have hmemg : q ∈ gv := List.mem_filter.mpr ⟨hq, by simpa using (hgn q.1 hc).1⟩
              exact hws q hmemg
            | false =>
              have hn : names.contains q.1 = true := by simp [names, namesOf]; exact ⟨q.2, hq⟩
              rw [h2out _ hc, h1 _ hn]; exact hρ' q hq
          refine ih ρ2 ?agree hρ2 (fun h hm' => hhyps h (List.mem_append_left _ hm')) ?measure
          case agree =>
            intro i hi
            have hgi : gn.contains i = false := by
              cases hc : gn.contains i with
              | false => rfl
              | true =>
                have hg := (hgn i hc).1
                have hb : bad i = true := by simp only [bad, hg, Bool.or_true]
                rw [hb] at hi; cases hi
            have hik : i ≠ k := by intro e; subst e; simp [bad] at hi
            rw [h2out i hgi]; simp only [ρ1, hik, ite_false]; exact hag i hi
          case measure =>
            have hlt := Atom.truth_holds.mp (hhyps _ (List.mem_append_right _ (List.mem_singleton_self _)))
            cases hlt with
            | bin ha hkv happ =>
              cases hkv
              rename_i va
              obtain ⟨a, rfl, haw⟩ := hasTy_int
                (Eval.typed hP hI ha (Env.typed_of_wellSorted hρ2) Stack.typed_nil hty)
              have hρ2k : ρ2 k = .int b := by rw [h2out k hgnk, hk1]
              change applyBin Op.lt Ty.bool (Ty.int w false) (Value.int a) (ρ2 k) = some (Value.bool true) at happ
              rw [hρ2k] at happ
              simp only [applyBin, Option.some.injEq, Value.bool.injEq] at happ
              have := bits_ult haw hbw (by simpa [Ty.signed, Ty.width] using happ)
              exact ⟨a, ha, by omega⟩
  obtain ⟨v, hv⟩ := hdef ρ hρ (fun L hL => hkept (fun _ _ => rfl) L hL) hh
  obtain ⟨b0, rfl, _⟩ := hasTy_int (Eval.typed hP hI hv (Env.typed_of_wellSorted hρ) Stack.typed_nil hty)
  exact main (b0 + 1) ρ (fun _ _ => rfl) hρ hh ⟨b0, hv, Nat.lt_succ_self _⟩

/-
naming a term: its value held in a fresh variable. nothing in the sequent reads that variable, so the
sequent holds where it does once it also holds the term's value, which it does wherever the term has one
-/
theorem name_sound (hP : P.wellTyped = true) (hI : I.WellTyped P)
    {locals : List Sequent} {s : Sequent} {t : Term} {z : Nat} {τ : Ty}
    (hty : typeOf P (paramCtx s.vars) [] t = some τ)
    (hz : (namesOf s.vars).contains z = false)
    (ht : t.varsIn (namesOf s.vars).contains = true)
    (hatoms : ∀ A ∈ s.atoms, A.varsIn (namesOf s.vars).contains = true)
    (hdef : ∀ ρ, Env.wellSorted P ρ s.vars → (∀ L ∈ locals, L.HoldsAt P I ρ) →
      (∀ h ∈ s.hyps, h.holds P I ρ) → ∃ v, Eval P I ρ [] t v)
    (hbody : SeqSound P I (locals.filter (·.untouched (· == z))) (nameBody s t z τ)) :
    SeqSound P I locals s := by
  intro ρ hρ hl hh
  obtain ⟨v, hv⟩ := hdef ρ hρ hl hh
  let names := namesOf s.vars
  have hznot : ∀ i, names.contains i = true → i ≠ z := by
    intro i hi e; subst e; rw [hz] at hi; cases hi
  let ρ1 : Env := fun i => if i = z then v else ρ i
  have h1 : ∀ i, names.contains i = true → ρ1 i = ρ i := by
    intro i hi; simp only [ρ1, hznot i hi, ite_false]
  have hatom : ∀ A ∈ s.atoms, A.holds P I ρ1 ↔ A.holds P I ρ := fun A hA => Atom.holds_frame h1 (hatoms A hA)
  have hv1 : Eval P I ρ1 [] t v := Eval.frame (fun i hi => (h1 i hi).symm) ht hv
  have hz1 : ρ1 z = v := by simp [ρ1]
  have hgoal := hbody ρ1 ?sorted ?lemmas ?hyps
  · exact (hatom s.goal (List.mem_cons_self ..)).mp hgoal
  case sorted =>
    intro q hq
    simp only [nameBody, List.mem_append, List.mem_singleton] at hq
    rcases hq with hq | rfl
    · have hc : names.contains q.1 = true := by simp [names, namesOf]; exact ⟨q.2, hq⟩
      rw [h1 _ hc]; exact hρ q hq
    · rw [hz1]; exact Eval.typed hP hI hv (Env.typed_of_wellSorted hρ) Stack.typed_nil hty
  case hyps =>
    intro h hm
    simp only [nameBody, List.mem_append, List.mem_singleton] at hm
    rcases hm with hm | rfl
    · exact (hatom h (List.mem_cons_of_mem _ hm)).mpr (hh h hm)
    · intro w
      constructor
      · intro hw; rw [Eval.det hw hv1, ← hz1]; exact .var
      · intro hw; cases hw; rw [hz1]; exact hv1
  case lemmas =>
    intro L hL
    have ⟨hLm, hLu⟩ := List.mem_filter.mp hL
    refine Sequent.holdsAt_frame hLu (fun i hi => ?_) (hl L hLm)
    have hiz : i ≠ z := by intro e; subst e; simp at hi
    simp only [ρ1, hiz, ite_false]

/-
a lemma of a proof's own: it holds wherever the sequent's hypotheses and lemmas do, for every value of
its own variables, which are fresh, so a sequent that read it holds as well
-/
theorem lemma_sound {locals : List Sequent} {s L : Sequent}
    (hown : ∀ i, (namesOf L.vars).contains i = true → (namesOf s.vars).contains i = false)
    (hatoms : ∀ A ∈ s.atoms, A.varsIn (namesOf s.vars).contains = true)
    (hproof : SeqSound P I (locals.filter (·.untouched (namesOf L.vars).contains))
      { vars := s.vars ++ L.vars, hyps := s.hyps ++ L.hyps, goal := L.goal })
    (hbody : SeqSound P I (locals ++ [L]) s) :
    SeqSound P I locals s := by
  intro ρ hρ hl hh
  refine hbody ρ hρ (fun M hM => ?_) hh
  rcases List.mem_append.mp hM with hM | hM
  · exact hl M hM
  · rw [List.mem_singleton] at hM
    subst hM
    intro vals hws hhyps
    let ρ' := override ρ (M.vars.map (·.1)) vals
    have hout : ∀ i, (namesOf M.vars).contains i = false → ρ' i = ρ i := by
      intro i hi
      simp only [namesOf] at hi
      simp only [ρ', override, hi]
      rfl
    have hnames : ∀ i, (namesOf s.vars).contains i = true → ρ' i = ρ i := by
      intro i hi
      apply hout
      cases hc : (namesOf M.vars).contains i with
      | false => rfl
      | true => rw [hown i hc] at hi; cases hi
    refine hproof ρ' ?sorted ?lemmas ?hyps
    case sorted =>
      intro q hq
      rcases List.mem_append.mp hq with hq | hq
      · have hc : (namesOf s.vars).contains q.1 = true := by simp [namesOf]; exact ⟨q.2, hq⟩
        rw [hnames _ hc]
        exact hρ q hq
      · exact hws q hq
    case lemmas =>
      intro N hN
      have ⟨hNm, hNu⟩ := List.mem_filter.mp hN
      exact Sequent.holdsAt_frame hNu (fun i hi => (hout i hi).symm) (hl N hNm)
    case hyps =>
      intro h hm
      rcases List.mem_append.mp hm with hm | hm
      · exact (Atom.holds_frame (fun i hi => (hnames i hi).symm) (hatoms h (List.mem_cons_of_mem _ hm))).mp (hh h hm)
      · exact hhyps h hm

theorem hasTy_bool {v : Value} (h : Value.hasTy P v .bool = true) : ∃ b, v = .bool b := by
  cases v <;> simp [Value.hasTy] at h
  exact ⟨_, rfl⟩

mutual
  theorem checkProof_sound (hP : P.wellTyped = true) (hI : I.WellTyped P) {laws : List Sequent}
      (hlaws : ∀ L ∈ laws, L.Valid P I) :
      ∀ (p : Proof) (locals : List Sequent) (s : Sequent), checkProof P laws locals s p = true →
        SeqSound P I locals s
    | .close d, locals, s, h => by
      intro ρ hρ hl hh
      simp only [checkProof] at h
      split at h
      · rename_i a ha
        rw [← Atom.eq_of_beq h]
        exact checkDeriv_sound (C := ⟨P, s.vars, s.hyps, laws ++ locals, #[]⟩) hP hI hρ hh
          (fun L hL => (List.mem_append.mp hL).elim (fun h => (hlaws L h).holdsAt ρ) (hl L)) (fun _ h => by simp at h) d ha
      · cases h
    | .cut a d p, locals, s, h => by
      intro ρ hρ hl hh
      simp only [checkProof] at h
      split at h
      · rename_i got hgot
        simp only [Bool.and_eq_true] at h
        have ha := checkDeriv_sound (C := ⟨P, s.vars, s.hyps, laws ++ locals, #[]⟩) hP hI hρ hh
          (fun L hL => (List.mem_append.mp hL).elim (fun h => (hlaws L h).holdsAt ρ) (hl L)) (fun _ h => by simp at h) d hgot
        rw [Atom.eq_of_beq h.1] at ha
        exact checkProof_sound hP hI hlaws p locals { s with hyps := s.hyps ++ [a] } h.2 ρ hρ hl
          (fun h hm => (List.mem_append.mp hm).elim (hh h) (fun hm => by
            rw [List.mem_singleton] at hm; subst hm; exact ha))
      · cases h
    | .split x gen fresh cases, locals, s, h => by
      simp only [checkProof] at h
      split at h
      · rename_i d hx
        split at h
        · rename_i D hD
          simp only [Bool.and_eq_true, List.all_eq_true] at h
          obtain ⟨⟨⟨⟨⟨hnd, _⟩, hfnd⟩, hfout⟩, hatoms⟩, hcases⟩ := h
          refine split_sound (gen := gen) hx hD (by simpa using hnd) (by simpa using hfnd)
            (fun f hf => by simpa using hfout f hf) hatoms ?_
          intro c C hC
          have := checkCases_sound hP hI hlaws cases 0 D.ctors fresh _ s x d gen hcases c C hC
          simp only [Nat.zero_add] at this
          exact this
        · cases h
      · cases h
    | .boolCases t d pt pf, locals, s, h => by
      intro ρ hρ hl hh
      simp only [checkProof, Bool.and_eq_true, beq_iff_eq] at h
      obtain ⟨⟨⟨⟨hsc, hty⟩, hdef⟩, htrue⟩, hfalse⟩ := h
      split at hdef
      · rename_i got hgot
        have hd := checkDeriv_sound (C := ⟨P, s.vars, s.hyps, laws ++ locals, #[]⟩) hP hI hρ hh
          (fun L hL => (List.mem_append.mp hL).elim (fun h => (hlaws L h).holdsAt ρ) (hl L)) (fun _ h => by simp at h) d hgot
        rw [Atom.eq_of_beq hdef] at hd
        obtain ⟨w, hw⟩ := hd
        have hwty := Eval.typed hP hI hw (Env.typed_of_wellSorted hρ) Stack.typed_nil hty
        obtain ⟨b, rfl⟩ := hasTy_bool hwty
        cases b with
        | true =>
          exact checkProof_sound hP hI hlaws pt locals _ htrue ρ hρ hl
            (fun h hm => (List.mem_append.mp hm).elim (hh h) (fun hm => by
              rw [List.mem_singleton] at hm; subst hm; exact Atom.truth_holds.mpr hw))
        | false =>
          exact checkProof_sound hP hI hlaws pf locals _ hfalse ρ hρ hl
            (fun h hm => (List.mem_append.mp hm).elim (hh h) (fun hm => by
              rw [List.mem_singleton] at hm; subst hm
              intro v; exact ⟨fun hv => by rw [Eval.det hv hw]; exact .bool,
                fun hv => by cases hv; exact hw⟩))
      · cases hdef
    | .induct m k gen d body, locals, s, h => by
      simp only [checkProof] at h
      split at h
      · rename_i w hty
        simp only [Bool.and_eq_true, Bool.not_eq_true'] at h
        obtain ⟨⟨⟨⟨hk, hm⟩, hatoms⟩, hd⟩, hbody⟩ := h
        split at hd
        · rename_i got hgot
          refine induct_sound hP hI hty hk hm (fun A hA => List.all_eq_true.mp hatoms A hA) ?_
            (checkProof_sound hP hI hlaws body _ _ hbody)
          intro ρ hρ hkl hh
          have := checkDeriv_sound
            (C := ⟨P, s.vars, s.hyps, laws ++ locals.filter (·.untouched (fun i => i == k || gen.contains i)), #[]⟩)
            hP hI hρ hh (fun L hL => (List.mem_append.mp hL).elim (fun h => (hlaws L h).holdsAt ρ) (hkl L)) (fun _ h => by simp at h) d hgot
          rw [Atom.eq_of_beq hd] at this
          exact this
        · cases hd
      · cases h
    | .name t z d body, locals, s, h => by
      simp only [checkProof] at h
      split at h
      · rename_i τ hty
        simp only [Bool.and_eq_true, Bool.not_eq_true'] at h
        obtain ⟨⟨⟨⟨⟨hz, _⟩, ht⟩, hatoms⟩, hd⟩, hbody⟩ := h
        split at hd
        · rename_i got hgot
          refine name_sound hP hI hty hz ht (fun A hA => List.all_eq_true.mp hatoms A hA) ?_
            (checkProof_sound hP hI hlaws body _ _ hbody)
          intro ρ hρ hl hh
          have := checkDeriv_sound (C := ⟨P, s.vars, s.hyps, laws ++ locals, #[]⟩) hP hI hρ hh
            (fun L hL => (List.mem_append.mp hL).elim (fun h => (hlaws L h).holdsAt ρ) (hl L)) (fun _ h => by simp at h) d hgot
          rw [Atom.eq_of_beq hd] at this
          exact this
        · cases hd
      · cases h
    | .lemma L pL body, locals, s, h => by
      simp only [checkProof, Bool.and_eq_true, List.all_eq_true] at h
      obtain ⟨⟨⟨hown, hatoms⟩, hproof⟩, hbody⟩ := h
      refine lemma_sound (fun i hi => ?_) (fun A hA => hatoms A hA)
        (checkProof_sound hP hI hlaws pL _ _ hproof) (checkProof_sound hP hI hlaws body _ _ hbody)
      have := hown i (by simpa using hi)
      simpa using this
    | .theory k sh, locals, s, h => by
      intro ρ hρ _ hh
      simp only [checkProof, Bool.and_eq_true] at h
      obtain ⟨hsh, hfact⟩ := h
      split at hfact
      · rename_i L hL
        simp only [Bool.and_eq_true, beq_iff_eq] at hfact
        obtain ⟨⟨hv, hhyps⟩, hgoal⟩ := hfact
        have hvalid := Law.valid_of_holds (SeqSound.fact_holds (I := I) hsh k L hL)
        rw [← Atom.eq_of_beq hgoal]
        refine hvalid ρ (by rw [Law.sequent, hv]; exact hρ) (fun a ha => hh a ?_)
        rw [← Atom.eq_of_beqList hhyps]; exact ha
      · cases hfact

  theorem checkCases_sound (hP : P.wellTyped = true) (hI : I.WellTyped P) {laws : List Sequent}
      (hlaws : ∀ L ∈ laws, L.Valid P I) :
      ∀ (cases : List Proof) (c0 : Nat) (ctors : List Constructor) (fresh : List (List Nat))
        (locals : List Sequent) (s : Sequent) (x d : Nat) (gen : List Nat),
        checkCases P laws locals s x d gen c0 ctors fresh cases = true →
        ∀ j C, ctors[j]? = some C → ∃ fs, fresh[j]? = some fs ∧ fs.length = C.fields.length ∧
          SeqSound P I (locals ++ (splitCase s x d (c0 + j) gen fs C.fields).2)
            (splitCase s x d (c0 + j) gen fs C.fields).1
    | [], c0, ctors, fresh, locals, s, x, d, gen, h, j, C, hC => by
      cases ctors with
      | nil => simp at hC
      | cons _ _ => cases fresh <;> simp [checkCases] at h
    | p :: ps, c0, ctors, fresh, locals, s, x, d, gen, h, j, C, hC => by
      cases ctors with
      | nil => simp at hC
      | cons C₀ cs =>
        cases fresh with
        | nil => simp [checkCases] at h
        | cons fs₀ fresh' =>
          simp only [checkCases, Bool.and_eq_true, beq_iff_eq] at h
          obtain ⟨⟨hlen, hp⟩, hrest⟩ := h
          cases j with
          | zero =>
            simp at hC; subst hC
            exact ⟨fs₀, rfl, hlen, by
              simpa using checkProof_sound hP hI hlaws p _ _ hp⟩
          | succ j =>
            simp at hC
            obtain ⟨fs, hfs, hl, hs⟩ := checkCases_sound hP hI hlaws ps (c0 + 1) cs fresh' locals s x d gen
              hrest j C hC
            exact ⟨fs, by simpa using hfs, hl, by
              have : c0 + 1 + j = c0 + (j + 1) := by omega
              rw [this] at hs; exact hs⟩
end

-- every law of a module, checked in order, holds under its axioms, and there is a reading to hold of
theorem checkLaws_sound {P : Program} {axioms laws : List Law} {proofs : List Proof}
    (h : checkLaws P axioms laws proofs = true) :
    (∃ I : Interp, I.WellTyped P) ∧
      ∀ I : Interp, I.WellTyped P → (∀ a ∈ axioms, a.Holds P I) → ∀ law ∈ laws, law.Holds P I := by
  simp only [checkLaws, Bool.and_eq_true] at h
  obtain ⟨⟨hP, _⟩, hgo⟩ := h
  refine ⟨Program.checkable_interp hP, ?_⟩
  replace hP := Program.checkable_typed hP
  intro I hI hax
  have go : ∀ (known : List Sequent), (∀ L ∈ known, L.Valid P I) → ∀ laws proofs,
      checkLaws.go P known laws proofs = true → ∀ law ∈ laws, law.Holds P I := by
    intro known hknown laws
    induction laws generalizing known with
    | nil => intro _ _ law hl; cases hl
    | cons law rest ih =>
      intro proofs hg
      cases proofs with
      | nil => simp [checkLaws.go] at hg
      | cons proof proofs =>
        simp only [checkLaws.go, Bool.and_eq_true] at hg
        obtain ⟨⟨_, hp⟩, hrest⟩ := hg
        have hvalid : law.sequent.Valid P I := fun ρ hρ hh =>
          checkProof_sound hP hI hknown proof [] law.sequent hp ρ hρ (fun _ hL => by cases hL) hh
        intro l hl
        rcases List.mem_cons.mp hl with rfl | hl
        · exact Law.holds_of_valid hvalid
        · exact ih (known ++ [law.sequent]) (fun L hL => (List.mem_append.mp hL).elim (hknown L)
            (fun hL => by rw [List.mem_singleton] at hL; subst hL; exact hvalid)) proofs hrest l hl
  exact go _ (fun L hL => by
    obtain ⟨a, ha, rfl⟩ := List.mem_map.mp hL
    exact Law.valid_of_holds (hax a ha)) laws proofs hgo

end EchoKernel
