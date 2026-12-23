# Round-off in the budget of the `face_flux` output

The `face_flux` output ([user guide](../user_guide/output.rst)) stores, per block and interval, the
accumulated face transports $X_f$ (`xfer1..3`), the EOS limiter's corrections $C_c$ (`eoscorr`) and the
states at both ends. For a set $B$ of cells with boundary faces $\partial B$, outward sign
$\sigma_f=\pm1$, areas $A_f$ and volumes $V_c$, each mass or species row leaves

$$R=\sum_{c\in B}V_c\,(u^{\rm end}_c-u^{\rm start}_c)+\sum_{f\in\partial B}\sigma_fA_fX_f-\sum_{c\in B}V_cC_c .$$

In exact arithmetic $R=0$. This page derives how far rounding can move it, $|R|\le B_{\rm state}+B_{\rm
register}+B_{\rm sum}$, plus $B_{\rm filter}$ with the acoustic filter. `tests/test_face_flux.py` forms the three terms beside a run and holds $R$ to them.
They are worst-case bounds: every rounding is counted with its largest size and one sign.

**Notation.** $\mathsf u=\varepsilon/2$ is the unit round-off, $\mathsf u_{64}=2^{-53}$, $\mathsf
u_{32}=2^{-24}$. A step has $n$ stages with weights $w_{0,s},w_{1,s},w_{2,s}$ and
$c_s=\prod_{t>s}w_{1,t}$. $T_f$ is the stage's face total in the flux register, $P_c=\Sigma_fA_f|T_f|$ over the
faces of cell $c$, and $G_f=\sum_{\rm steps}\sum_sc_sw_{2,s}\,\Delta t\,|T_f|$ the gross transport per area. Products of
round-offs are dropped.

## 1. Why the exact budget closes

A stage limits the state on entry ($u\to u+e_s$), advances it, and limits the result ($u\to u+d_s$):

$$u_{s+1}=w_{0,s}u_0+w_{1,s}(u_s+e_s)-w_{2,s}\,\Delta t\,V^{-1}\textstyle\sum_f\pm A_fT_f+d_s .$$

With $w_0+w_1=1$ the difference $u_s-u_0$ obeys a linear recursion, whose end value is

$$u_n-u_0=-V^{-1}\sum_f\pm A_fS_f+\sum_s\Big(c_sw_{1,s}\,e_s+c_s\,d_s\Big),\qquad S_f=\sum_sc_sw_{2,s}\,\Delta t\,T_f .$$

$S_f$ is the register's stored accepted-step field, per unit area, and the bracket is what `eoscorr` adds per
step. A redo's restore limits $u_0$ itself before the next attempt: weight 1. Two blocks that share a face
hold the same $T_f$, so interior faces of $B$ cancel. The state weights must sum to one exactly:
`LimiterLedger` refuses a stage with $w_0\ne1-w_1$ in floating point. $1-w_1$ is exact for the weights
in use (Sterbenz for $w_1\ge1/2$; $w_1=1/4$ and $1-2/3$ by construction in the pinned pyharp, 2.7.17 or newer).

## 2. State update, $B_{\rm state}$

Per cell, row and stage. The divergence multiplies ($A_fT_f$, 1), subtracts (1), adds the three directions
(at most 2) and divides by $V$ (1); $\Delta t$ multiplies (1): 6 roundings of at most $\mathsf
u\,\Delta t\,P_c$.

**FP64 state** (weighted combine, `rk_stage.cu` and pyharp): $(w_0u_0+w_1u_s)+w_2\delta u$ rounds each product
once, the state terms twice more and $w_2\delta u$ once more. The registered weights are the ones used, so
they add nothing.

$$B_{\rm state}=\mathsf u_{64}\sum_{\rm steps}\sum_sc_s\sum_{c\in B}\Big[3V_c\big(w_{0,s}|u_0|+w_{1,s}|u_s|\big)+8\,w_{2,s}\,\Delta t\,P_c\Big].$$

**FP32 state** (`dynamics.perturbation`, `precision: float32`; $u$ is then the stored departure): the areas, the
volume and $\Delta t$ are rounded to FP32 first, 3 more on the divergence. The combine is the delta form
$u_0+w_1(u_s-u_0)+w_2\delta u$. On either backend its terms take at most 2 roundings on $u_0$, 5 on
$w_1(u_s-u_0)$ (the difference, the weight's cast, the product, two sums) and 4 on $w_2\delta u$. With
$|u_s-u_0|\le|u_s|+|u_0|$:

$$B_{\rm state}=\mathsf u_{32}\sum_{\rm steps}\sum_sc_s\sum_{c\in B}\Big[V_c\big((2+5w_{1,s})|u_0|+5w_{1,s}|u_s|\big)+13\,w_{2,s}\,\Delta t\,P_c\Big].$$

## 3. Register fold, $B_{\rm register}$

$S\leftarrow w_1S+(w_2\Delta t)T$ rounds a stage's term three times when it enters ($w_2\Delta t$, the product, the
sum) and twice in each later stage: at most $2n+1$. In the FP32 perturbation mode the register also books in
FP32, where the casts of $w_2\Delta t$ and $w_1$ make it $3n+1$:

$$B_{\rm register}=(2n+1)\,\mathsf u_{64}\sum_{f\in\partial B}A_fG_f\qquad\text{or}\qquad(3n+1)\,\mathsf u_{32}\sum_{f\in\partial B}A_fG_f .$$

The output cannot remove this term: it widens the stored $S_f$ exactly and leaves the register's precision
alone.

## 4. FP64 sums, $B_{\rm sum}$

Over $N$ accepted steps each face adds $N$ times and is multiplied by $A_f$ once. Each end state adds
its reference (perturbation form) and is multiplied by $V_c$. A correction is a difference (1), a weight (at most
$n$), a sum over the $2n+1$ call sites and $N$ steps, and a product. The reader's own sum is exact
(`math.fsum`). With $D_c=\sum|\text{weighted corrections}|$:

$$B_{\rm sum}=\mathsf u_{64}\Big[(N+1)\sum_{f\in\partial B}A_fG_f+2\sum_{c\in B}V_c\big(|u^{\rm end}_c|+|u^{\rm start}_c|\big)+(3n+3+N)\sum_{c\in B}V_cD_c\Big].$$

The test's corrections have one sign per cell and row (a deficit is filled, its donors pay), so there
$D_c=|C_c|$.

## 5. Acoustic filter, 3-D grids

`dynamics.acoustic-filter` changes $\delta u$ after the transport. On a 3-D grid it joins only cells that share a
face. Cell $i$ receives from its neighbour $j$

$$f_{ij}=\lambda\,\mu'\,\mathrm{clamp}(r_j-r_i)\,\min(1,V_j/V_i),\qquad
V_if_{ij}=-V_jf_{ji}=\lambda\mu'\,\mathrm{clamp}(r_j-r_i)\,\min(V_i,V_j)\equiv m_f ,$$

split into dry air and species by the donor's mass fractions. $r$, the donor limits and $V$ in the ghosts are the
neighbour's own values, so $m_f$ is one number per face. The register's total takes $m_f/(A_f\Delta t)$, and the fold
of section 1 weighs it as it weighs the transport. With $q_f=|m_f|/(A_f\Delta t)$ per row, $n_s$ species,
$Q_c=\Sigma_fA_fq_f$ over the faces of cell $c$, and $P_c$ now the transport alone:

- **In the cell.** The kernel forms $f_{ij}$ with 5 roundings and a species share with 6. The dry share subtracts
  the $n_s$ species shares, at most $11+n_s$. Adding the six pairs takes 5 more, adding to $\delta u$ one, and
  $w_2\delta u$ two: $19+n_s$. In FP32 the two volumes and $\lambda$ are rounded first and $w_2\delta u$ takes
  two more: $24+n_s$.
- **On the face.** The post forms $m_f/(A_f\Delta t)$ with 6 roundings, the species share with 7 and the dry
  share with at most $14+n_s$. In FP32 the area, the volume, $\lambda\mu'$ and $\Delta t$ are rounded first: $18+n_s$. Adding
  it to the total rounds $|T_f|$ once.

$$B_{\rm filter}=\mathsf u\sum_{\rm steps}\sum_sc_sw_{2,s}\,\Delta t\Big[k_c\sum_{c\in B}Q_c+\sum_{f\in\partial
B}A_f\big(k_fq_f+|T_f|\big)\Big],\quad (k_c,k_f)=(19+n_s,14+n_s)\ \text{or}\ (24+n_s,18+n_s).$$

The test takes $q_f$ from the difference of the register totals of two runs, with and without the output. In a plane
or a column the filter also joins cells two and three apart and across diagonals. No single face carries those
transfers, and the output refuses the combination.

## 6. What the bound does not cover

- **Vertical implicit correction.** Its species transfers enter the register as a prefix sum over the column,
  whose rounding is not in the terms above. The test reports $R$ for it and does not hold it to $B$.
- **Changes the output does not record:** forcing, saturation adjustment, chemistry, changes made outside snapy.
- **Two copies of a shared face.** The bound assumes they are equal. The test compares them bit for bit
  first, before the canonical copy replaces the other.
