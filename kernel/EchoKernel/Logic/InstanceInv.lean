import EchoKernel.Logic.InstanceRel

/-
what a typed term and its instance are, read back constructor by constructor
-/

namespace EchoKernel

variable {P : Program} {M : InstMap} {Γ : Ctx} {Δ : List (List Ty)}

theorem ty_var {i : Nat} {ty τ : Ty} (h : typeOf P Γ Δ (.var i ty) = some τ) : Γ i = some ty ∧ τ = ty := by
  simp only [typeOf] at h; split at h
  · cases h; exact ⟨by assumption, rfl⟩
  · cases h

theorem ty_field {d i : Nat} {ty τ : Ty} (h : typeOf P Γ Δ (.field d i ty) = some τ) :
    (Δ[d]? >>= (·[i]?)) = some ty ∧ τ = ty := by
  simp only [typeOf] at h; split at h
  · cases h; exact ⟨by assumption, rfl⟩
  · cases h

theorem ty_int {ty τ : Ty} {b : Nat} (h : typeOf P Γ Δ (.int ty b) = some τ) : M.plain ty = true ∧ τ = ty := by
  simp only [typeOf] at h; split at h
  · cases h; exact ⟨rfl, rfl⟩
  · cases h

theorem ty_ctor {d c : Nat} {args : List Term} {τ : Ty} (h : typeOf P Γ Δ (.ctor d c args) = some τ) :
    ∃ tys, P.ctorFields? d c = some tys ∧ typeOfList P Γ Δ args = some tys ∧ τ = .data d := by
  simp only [typeOf] at h; split at h
  · rename_i tys htys
    split at h
    · cases h; exact ⟨tys, htys, by assumption, rfl⟩
    · cases h
  · cases h

theorem ty_app {fn : Nat} {ty τ : Ty} {args : List Term} (h : typeOf P Γ Δ (.app fn ty args) = some τ) :
    ∃ F, P.functions[fn]? = some F ∧ typeOfList P Γ Δ args = some (F.params.map (·.2)) ∧ F.result = ty ∧ τ = ty := by
  simp only [typeOf] at h; split at h
  · rename_i F hF
    split at h
    · rename_i hc; cases h; exact ⟨F, hF, hc.1, hc.2, rfl⟩
    · cases h
  · cases h

theorem ty_match {ty τ : Ty} {s : Term} {arms : List Term} (h : typeOf P Γ Δ (.match ty s arms) = some τ) :
    ∃ d D, typeOf P Γ Δ s = some (.data d) ∧ P.datatypes[d]? = some D ∧ armsTyped P Γ Δ D.ctors arms ty = true ∧
      τ = ty := by
  simp only [typeOf] at h; split at h
  · rename_i d hd
    split at h
    · rename_i D hD
      split at h
      · cases h; exact ⟨d, D, hd, hD, by assumption, rfl⟩
      · cases h
    · cases h
  · cases h

theorem ty_ite {c a b : Term} {τ : Ty} (h : typeOf P Γ Δ (.ite c a b) = some τ) :
    typeOf P Γ Δ c = some .bool ∧ typeOf P Γ Δ a = some τ ∧ typeOf P Γ Δ b = some τ := by
  simp only [typeOf] at h; split at h
  · rename_i τ₁ τ₂ h₀ h₁ h₂
    split at h
    · rename_i he; cases h; subst he; exact ⟨h₀, h₁, h₂⟩
    · cases h
  · cases h

theorem ty_un {op : Op} {ty a τ : Ty} {x : Term} (h : typeOf P Γ Δ (.un op ty a x) = some τ) :
    typeOf P Γ Δ x = some a ∧ unTyOk op ty a = true ∧ τ = ty := by
  simp only [typeOf] at h; split at h
  · rename_i hc; cases h; exact ⟨hc.1, hc.2, rfl⟩
  · cases h

theorem ty_bin {op : Op} {ty a τ : Ty} {x y : Term} (h : typeOf P Γ Δ (.bin op ty a x y) = some τ) :
    typeOf P Γ Δ x = some a ∧ typeOf P Γ Δ y = some a ∧ binTyOk op ty a = true ∧ τ = ty := by
  simp only [typeOf] at h; split at h
  · rename_i hc; cases h; exact ⟨hc.1, hc.2.1, hc.2.2, rfl⟩
  · cases h

theorem ty_cons {t : Term} {ts : List Term} {τs : List Ty} (h : typeOfList P Γ Δ (t :: ts) = some τs) :
    ∃ τ τs', typeOf P Γ Δ t = some τ ∧ typeOfList P Γ Δ ts = some τs' ∧ τs = τ :: τs' := by
  simp only [typeOfList] at h; split at h
  · rename_i τ τs' h₁ h₂; cases h; exact ⟨τ, τs', h₁, h₂, rfl⟩
  · cases h

theorem ty_nil {τs : List Ty} (h : typeOfList P Γ Δ [] = some τs) : τs = [] := by
  simp only [typeOfList] at h; cases h; rfl

theorem typeOf_synTy : ∀ {t : Term} {τ : Ty}, typeOf P Γ Δ t = some τ → t.synTy = τ
  | .var .., _, h => (ty_var h).2.symm
  | .field .., _, h => (ty_field h).2.symm
  | .int .., _, h => (ty_int (M := default) h).2.symm
  | .bool _, _, h => by simp only [typeOf] at h; cases h; rfl
  | .ctor .., _, h => by obtain ⟨_, _, _, rfl⟩ := ty_ctor h; rfl
  | .app .., _, h => by obtain ⟨_, _, _, _, rfl⟩ := ty_app h; rfl
  | .match .., _, h => by obtain ⟨_, _, _, _, _, rfl⟩ := ty_match h; rfl
  | .ite _ a _, _, h => by simp only [Term.synTy]; exact typeOf_synTy (ty_ite h).2.1
  | .un .., _, h => by obtain ⟨_, _, rfl⟩ := ty_un h; rfl
  | .bin .., _, h => by obtain ⟨_, _, _, rfl⟩ := ty_bin h; rfl
  | .stop _, _, h => by simp only [typeOf] at h; cases h; rfl

theorem unTyOk_plain {op : Op} {ty a : Ty} (h : unTyOk op ty a = true) : M.plain ty = true ∧ M.plain a = true := by
  cases op <;> cases ty <;> cases a <;> simp [unTyOk] at h <;> exact ⟨rfl, rfl⟩

theorem binTyOk_plain {op : Op} {ty a : Ty} (h : binTyOk op ty a = true) :
    M.plain ty = true ∧ (op ≠ .eq → M.plain a = true) := by
  cases op <;> cases ty <;> simp [binTyOk] at h <;> (try subst h) <;> simp [InstMap.plain] <;> cases a <;>
    simp_all [InstMap.plain]

-- the instance, read forward
theorem inst_ctor {d c : Nat} {args : List Term} {t' : Term} (h : (Term.ctor d c args).inst M = some t') :
    M.carrier d = false ∧ ∃ args', Term.instList M args = some args' ∧ t' = .ctor ((M.sorts.lookup d).getD d) c args' := by
  simp only [Term.inst] at h
  split at h
  · cases h
  · rename_i hc
    split at h
    · rename_i args' ha; cases h; exact ⟨by simpa using hc, args', ha, rfl⟩
    · cases h

theorem inst_app {f : Nat} {ty : Ty} {args : List Term} {t' : Term} (h : (Term.app f ty args).inst M = some t') :
    ∃ g args', M.fns.lookup f = some g ∧ Term.instList M args = some args' ∧ t' = .app g (M.ty ty) args' := by
  simp only [Term.inst] at h
  split at h
  · rename_i g args' hg ha; cases h; exact ⟨g, args', hg, ha, rfl⟩
  · cases h

theorem inst_match {ty : Ty} {s : Term} {arms : List Term} {t' : Term} (h : (Term.match ty s arms).inst M = some t') :
    (∀ d, s.synTy = .data d → M.carrier d = false) ∧
      ∃ s' arms', s.inst M = some s' ∧ Term.instList M arms = some arms' ∧ t' = .match (M.ty ty) s' arms' := by
  simp only [Term.inst] at h
  split at h
  · rename_i d hd
    split at h
    · cases h
    · rename_i hc
      split at h
      · rename_i s' arms' hs ha
        cases h
        refine ⟨fun d' hd' => ?_, s', arms', hs, ha, rfl⟩
        rw [hd] at hd'; cases hd'; simpa using hc
      · cases h
  · cases h

theorem inst_ite {c a b t' : Term} (h : (Term.ite c a b).inst M = some t') :
    ∃ c' a' b', c.inst M = some c' ∧ a.inst M = some a' ∧ b.inst M = some b' ∧ t' = .ite c' a' b' := by
  simp only [Term.inst] at h
  split at h
  · rename_i c' a' b' h₁ h₂ h₃; cases h; exact ⟨c', a', b', h₁, h₂, h₃, rfl⟩
  · cases h

theorem inst_un {op : Op} {ty a : Ty} {x t' : Term} (h : (Term.un op ty a x).inst M = some t') :
    ∃ x', x.inst M = some x' ∧ t' = .un op (M.ty ty) (M.ty a) x' := by
  simp only [Term.inst] at h
  split at h
  · rename_i x' hx; cases h; exact ⟨x', hx, rfl⟩
  · cases h

theorem inst_bin {op : Op} {ty a : Ty} {x y t' : Term} (h : (Term.bin op ty a x y).inst M = some t') :
    ∃ x' y', x.inst M = some x' ∧ y.inst M = some y' ∧ t' = .bin op (M.ty ty) (M.ty a) x' y' := by
  simp only [Term.inst] at h
  split at h
  · rename_i x' y' hx hy; cases h; exact ⟨x', y', hx, hy, rfl⟩
  · cases h

theorem instList_cons {t : Term} {ts : List Term} {ts' : List Term} (h : Term.instList M (t :: ts) = some ts') :
    ∃ t'' ts'', t.inst M = some t'' ∧ Term.instList M ts = some ts'' ∧ ts' = t'' :: ts'' := by
  simp only [Term.instList] at h
  split at h
  · rename_i a b h₁ h₂; cases h; exact ⟨a, b, h₁, h₂, rfl⟩
  · cases h

theorem instList_nil {ts' : List Term} (h : Term.instList M [] = some ts') : ts' = [] := by
  simp only [Term.instList] at h; cases h; rfl

-- the instance, read back from its head
theorem inst_to_var {t : Term} {i : Nat} {ty' : Ty} (h : t.inst M = some (.var i ty')) :
    ∃ ty, t = .var i ty ∧ M.ty ty = ty' := by
  cases t with
  | var j ty => simp [Term.inst] at h; obtain ⟨rfl, rfl⟩ := h; exact ⟨ty, rfl, rfl⟩
  | ctor => obtain ⟨_, _, _, h⟩ := inst_ctor h; cases h
  | app => obtain ⟨_, _, _, _, h⟩ := inst_app h; cases h
  | «match» => obtain ⟨_, _, _, _, _, h⟩ := inst_match h; cases h
  | ite => obtain ⟨_, _, _, _, _, _, h⟩ := inst_ite h; cases h
  | un => obtain ⟨_, _, h⟩ := inst_un h; cases h
  | bin => obtain ⟨_, _, _, _, h⟩ := inst_bin h; cases h
  | _ => simp [Term.inst] at h

theorem inst_to_field {t : Term} {d i : Nat} {ty' : Ty} (h : t.inst M = some (.field d i ty')) :
    ∃ ty, t = .field d i ty ∧ M.ty ty = ty' := by
  cases t with
  | field d' i' ty => simp [Term.inst] at h; obtain ⟨rfl, rfl, rfl⟩ := h; exact ⟨ty, rfl, rfl⟩
  | ctor => obtain ⟨_, _, _, h⟩ := inst_ctor h; cases h
  | app => obtain ⟨_, _, _, _, h⟩ := inst_app h; cases h
  | «match» => obtain ⟨_, _, _, _, _, h⟩ := inst_match h; cases h
  | ite => obtain ⟨_, _, _, _, _, _, h⟩ := inst_ite h; cases h
  | un => obtain ⟨_, _, h⟩ := inst_un h; cases h
  | bin => obtain ⟨_, _, _, _, h⟩ := inst_bin h; cases h
  | _ => simp [Term.inst] at h

theorem inst_to_int {t : Term} {ty : Ty} {b : Nat} (h : t.inst M = some (.int ty b)) : t = .int ty b := by
  cases t with
  | int ty' b' => simp [Term.inst] at h; obtain ⟨rfl, rfl⟩ := h; rfl
  | ctor => obtain ⟨_, _, _, h⟩ := inst_ctor h; cases h
  | app => obtain ⟨_, _, _, _, h⟩ := inst_app h; cases h
  | «match» => obtain ⟨_, _, _, _, _, h⟩ := inst_match h; cases h
  | ite => obtain ⟨_, _, _, _, _, _, h⟩ := inst_ite h; cases h
  | un => obtain ⟨_, _, h⟩ := inst_un h; cases h
  | bin => obtain ⟨_, _, _, _, h⟩ := inst_bin h; cases h
  | _ => simp [Term.inst] at h

theorem inst_to_bool {t : Term} {b : Bool} (h : t.inst M = some (.bool b)) : t = .bool b := by
  cases t with
  | bool b' => simp [Term.inst] at h; rw [h]
  | ctor => obtain ⟨_, _, _, h⟩ := inst_ctor h; cases h
  | app => obtain ⟨_, _, _, _, h⟩ := inst_app h; cases h
  | «match» => obtain ⟨_, _, _, _, _, h⟩ := inst_match h; cases h
  | ite => obtain ⟨_, _, _, _, _, _, h⟩ := inst_ite h; cases h
  | un => obtain ⟨_, _, h⟩ := inst_un h; cases h
  | bin => obtain ⟨_, _, _, _, h⟩ := inst_bin h; cases h
  | _ => simp [Term.inst] at h

theorem inst_to_ctor {t : Term} {d' c : Nat} {args' : List Term} (h : t.inst M = some (.ctor d' c args')) :
    ∃ d args, t = .ctor d c args ∧ M.carrier d = false ∧ (M.sorts.lookup d).getD d = d' ∧
      Term.instList M args = some args' := by
  cases t with
  | ctor d c' args =>
    obtain ⟨hc, args'', ha, he⟩ := inst_ctor h
    cases he; exact ⟨d, args, rfl, hc, rfl, ha⟩
  | app => obtain ⟨_, _, _, _, h⟩ := inst_app h; cases h
  | «match» => obtain ⟨_, _, _, _, _, h⟩ := inst_match h; cases h
  | ite => obtain ⟨_, _, _, _, _, _, h⟩ := inst_ite h; cases h
  | un => obtain ⟨_, _, h⟩ := inst_un h; cases h
  | bin => obtain ⟨_, _, _, _, h⟩ := inst_bin h; cases h
  | _ => simp [Term.inst] at h

theorem inst_to_app {t : Term} {g : Nat} {ty' : Ty} {args' : List Term} (h : t.inst M = some (.app g ty' args')) :
    ∃ f ty args, t = .app f ty args ∧ M.fns.lookup f = some g ∧ M.ty ty = ty' ∧ Term.instList M args = some args' := by
  cases t with
  | app f ty args =>
    obtain ⟨g', args'', hg, ha, he⟩ := inst_app h
    cases he; exact ⟨f, ty, args, rfl, hg, rfl, ha⟩
  | ctor => obtain ⟨_, _, _, h⟩ := inst_ctor h; cases h
  | «match» => obtain ⟨_, _, _, _, _, h⟩ := inst_match h; cases h
  | ite => obtain ⟨_, _, _, _, _, _, h⟩ := inst_ite h; cases h
  | un => obtain ⟨_, _, h⟩ := inst_un h; cases h
  | bin => obtain ⟨_, _, _, _, h⟩ := inst_bin h; cases h
  | _ => simp [Term.inst] at h

theorem inst_to_match {t : Term} {ty' : Ty} {s' : Term} {arms' : List Term}
    (h : t.inst M = some (.match ty' s' arms')) :
    ∃ ty s arms, t = .match ty s arms ∧ (∀ d, s.synTy = .data d → M.carrier d = false) ∧ s.inst M = some s' ∧
      Term.instList M arms = some arms' ∧ M.ty ty = ty' := by
  cases t with
  | «match» ty s arms =>
    obtain ⟨hc, s'', arms'', hs, ha, he⟩ := inst_match h
    cases he; exact ⟨ty, s, arms, rfl, hc, hs, ha, rfl⟩
  | ctor => obtain ⟨_, _, _, h⟩ := inst_ctor h; cases h
  | app => obtain ⟨_, _, _, _, h⟩ := inst_app h; cases h
  | ite => obtain ⟨_, _, _, _, _, _, h⟩ := inst_ite h; cases h
  | un => obtain ⟨_, _, h⟩ := inst_un h; cases h
  | bin => obtain ⟨_, _, _, _, h⟩ := inst_bin h; cases h
  | _ => simp [Term.inst] at h

theorem inst_to_ite {t : Term} {c' a' b' : Term} (h : t.inst M = some (.ite c' a' b')) :
    ∃ c a b, t = .ite c a b ∧ c.inst M = some c' ∧ a.inst M = some a' ∧ b.inst M = some b' := by
  cases t with
  | ite c a b =>
    obtain ⟨c'', a'', b'', h₁, h₂, h₃, he⟩ := inst_ite h
    cases he; exact ⟨c, a, b, rfl, h₁, h₂, h₃⟩
  | ctor => obtain ⟨_, _, _, h⟩ := inst_ctor h; cases h
  | app => obtain ⟨_, _, _, _, h⟩ := inst_app h; cases h
  | «match» => obtain ⟨_, _, _, _, _, h⟩ := inst_match h; cases h
  | un => obtain ⟨_, _, h⟩ := inst_un h; cases h
  | bin => obtain ⟨_, _, _, _, h⟩ := inst_bin h; cases h
  | _ => simp [Term.inst] at h

theorem inst_to_un {t : Term} {op : Op} {ty' a' : Ty} {x' : Term} (h : t.inst M = some (.un op ty' a' x')) :
    ∃ ty a x, t = .un op ty a x ∧ M.ty ty = ty' ∧ M.ty a = a' ∧ x.inst M = some x' := by
  cases t with
  | un op' ty a x =>
    obtain ⟨x'', hx, he⟩ := inst_un h
    cases he; exact ⟨ty, a, x, rfl, rfl, rfl, hx⟩
  | ctor => obtain ⟨_, _, _, h⟩ := inst_ctor h; cases h
  | app => obtain ⟨_, _, _, _, h⟩ := inst_app h; cases h
  | «match» => obtain ⟨_, _, _, _, _, h⟩ := inst_match h; cases h
  | ite => obtain ⟨_, _, _, _, _, _, h⟩ := inst_ite h; cases h
  | bin => obtain ⟨_, _, _, _, h⟩ := inst_bin h; cases h
  | _ => simp [Term.inst] at h

theorem inst_to_bin {t : Term} {op : Op} {ty' a' : Ty} {x' y' : Term} (h : t.inst M = some (.bin op ty' a' x' y')) :
    ∃ ty a x y, t = .bin op ty a x y ∧ M.ty ty = ty' ∧ M.ty a = a' ∧ x.inst M = some x' ∧ y.inst M = some y' := by
  cases t with
  | bin op' ty a x y =>
    obtain ⟨x'', y'', hx, hy, he⟩ := inst_bin h
    cases he; exact ⟨ty, a, x, y, rfl, rfl, rfl, hx, hy⟩
  | ctor => obtain ⟨_, _, _, h⟩ := inst_ctor h; cases h
  | app => obtain ⟨_, _, _, _, h⟩ := inst_app h; cases h
  | «match» => obtain ⟨_, _, _, _, _, h⟩ := inst_match h; cases h
  | ite => obtain ⟨_, _, _, _, _, _, h⟩ := inst_ite h; cases h
  | un => obtain ⟨_, _, h⟩ := inst_un h; cases h
  | _ => simp [Term.inst] at h

theorem instList_to_cons {ts : List Term} {t' : Term} {ts' : List Term} (h : Term.instList M ts = some (t' :: ts')) :
    ∃ t ts₀, ts = t :: ts₀ ∧ t.inst M = some t' ∧ Term.instList M ts₀ = some ts' := by
  cases ts with
  | nil => simp [Term.instList] at h
  | cons t ts₀ =>
    obtain ⟨a, b, h₁, h₂, he⟩ := instList_cons h
    cases he; exact ⟨t, ts₀, rfl, h₁, h₂⟩

theorem instList_to_nil {ts : List Term} (h : Term.instList M ts = some []) : ts = [] := by
  cases ts with
  | nil => rfl
  | cons t ts₀ => obtain ⟨_, _, _, _, he⟩ := instList_cons h; cases he

theorem instList_get : ∀ {ts ts' : List Term}, Term.instList M ts = some ts' →
    ∀ {i : Nat} {t : Term}, ts[i]? = some t → ∃ t', ts'[i]? = some t' ∧ t.inst M = some t'
  | [], _, _, _, _, h => by simp at h
  | t :: ts, ts', h, i, u, hu => by
    obtain ⟨a, b, h₁, h₂, rfl⟩ := instList_cons h
    cases i with
    | zero => simp at hu; subst hu; exact ⟨a, rfl, h₁⟩
    | succ i => simp at hu ⊢; exact instList_get h₂ hu

theorem instList_get_rev : ∀ {ts ts' : List Term}, Term.instList M ts = some ts' →
    ∀ {i : Nat} {t' : Term}, ts'[i]? = some t' → ∃ t, ts[i]? = some t ∧ t.inst M = some t'
  | [], ts', h, _, _, hu => by rw [instList_nil h] at hu; simp at hu
  | t :: ts, ts', h, i, u, hu => by
    obtain ⟨a, b, h₁, h₂, rfl⟩ := instList_cons h
    cases i with
    | zero => simp at hu; subst hu; exact ⟨t, rfl, h₁⟩
    | succ i => simp at hu ⊢; exact instList_get_rev h₂ hu

theorem eqFreeList_get {S : List Nat} : ∀ {ts : List Term}, Term.eqFreeList M S ts = true →
    ∀ {i : Nat} {t : Term}, ts[i]? = some t → t.eqFree M S = true
  | [], _, _, _, h => by simp at h
  | t :: ts, h, i, u, hu => by
    simp only [Term.eqFreeList, Bool.and_eq_true] at h
    cases i with
    | zero => simp at hu; subst hu; exact h.1
    | succ i => simp at hu; exact eqFreeList_get h.2 hu

end EchoKernel
