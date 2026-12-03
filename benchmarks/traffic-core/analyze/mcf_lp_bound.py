import json
import struct
import time
import numpy as np
import scipy.sparse as sp
from scipy.optimize import linprog

DATA_DIR = "/var/tmp/scratch/prop-slice-1pct-10pct/data_10pct"
DEMAND_TSV = "/var/tmp/scratch/online-dual-pibt-mld/native_nt_7k_demand.tsv"
OUT_JSON = "/var/tmp/scratch/so-ltm-lp-bound/ltm_lp_bound_10pct.json"

t0 = time.time()
with open(f"{DATA_DIR}/csr.bin", "rb") as f:
    n_seg, m_man = struct.unpack("<II", f.read(8))
    offsets = np.frombuffer(f.read((n_seg + 1) * 4), dtype=np.uint32)
    targets = np.frombuffer(f.read(m_man * 4), dtype=np.uint32)

with open(f"{DATA_DIR}/geometry_flat.bin", "rb") as f:
    gn, gpts = struct.unpack("<II", f.read(8))
    ends = np.frombuffer(f.read((n_seg + 1) * 4), dtype=np.uint32)
    if ((2 + n_seg + 1) % 2) != 0:
        f.read(4)
    f.seek(gpts * 8, 1)
    accum_lens = np.frombuffer(f.read(gpts * 4), dtype=np.float32)
    seg_len = accum_lens[ends[1:] - 1]

# Approximate w_kin from seg_len / 15.0 (or attributes.bin)
with open(f"{DATA_DIR}/attributes.bin", "rb") as f:
    an, am = struct.unpack("<II", f.read(8))
    raw_attr = f.read()
    rec_size = len(raw_attr) // n_seg
    # t_free_base is at byte offset 12 (float32 index 3) in ExtendedAttributes
    t_free = np.frombuffer(raw_attr, dtype=np.float32)[3 :: (rec_size // 4)][:n_seg]
    t_free = np.where(np.isfinite(t_free) & (t_free > 0.0), t_free, seg_len / 15.0)
    w_kin = np.maximum(1.0, np.ceil(t_free))

seg_cap = np.ones(n_seg, dtype=np.float64)

# Load OD demands and aggregate destinations into K=16 zones
K = 16
zone_of = np.arange(n_seg, dtype=np.int32) * K // n_seg
p_uz = np.zeros((n_seg, K), dtype=np.float64)
q_cnt = 0
with open(DEMAND_TSV, "r") as f:
    next(f)
    for line in f:
        parts = line.split()
        if len(parts) < 3:
            continue
        o, d = int(parts[1]), int(parts[2])
        z = zone_of[d]
        if zone_of[o] != z:
            p_uz[o, z] += 1.0
        q_cnt += 1
p_uz /= q_cnt

# Build MCF-LP:
# Variables: [f_{a, z} for a in 0..m_man-1, z in 0..K-1] (size m_man*K), then lambda (index m_man*K)
n_vars = m_man * K + 1
lam_idx = m_man * K
c = np.zeros(n_vars, dtype=np.float64)
c[lam_idx] = -86400.0  # maximize 86400 * lambda

# Edge source array u_of_a
u_of_a = np.repeat(np.arange(n_seg, dtype=np.int32), np.diff(offsets))
v_of_a = targets.astype(np.int32)

# Equality constraints: for each (u, z) where zone_of[u] != z:
#   outflow(u, z) - inflow(u, z) - p_uz[u, z] * lambda = 0
rows_eq, cols_eq, vals_eq = [], [], []
eq_id = np.full((n_seg, K), -1, dtype=np.int32)
n_eq = 0
for u in range(n_seg):
    zu = zone_of[u]
    for z in range(K):
        if z != zu:
            eq_id[u, z] = n_eq
            n_eq += 1

for z in range(K):
    base = z * m_man
    # +1 for outgoing u_of_a
    mask_u = zone_of[u_of_a] != z
    idx_u = np.where(mask_u)[0]
    rows_eq.append(eq_id[u_of_a[idx_u], z])
    cols_eq.append(base + idx_u)
    vals_eq.append(np.ones(len(idx_u)))
    # -1 for incoming v_of_a
    mask_v = zone_of[v_of_a] != z
    idx_v = np.where(mask_v)[0]
    rows_eq.append(eq_id[v_of_a[idx_v], z])
    cols_eq.append(base + idx_v)
    vals_eq.append(-np.ones(len(idx_v)))
    # -p_uz[u, z] for lambda
    nz_u = np.where(p_uz[:, z] > 0)[0]
    rows_eq.append(eq_id[nz_u, z])
    cols_eq.append(np.full(len(nz_u), lam_idx))
    vals_eq.append(-p_uz[nz_u, z])

A_eq = sp.csr_matrix(
    (np.concatenate(vals_eq), (np.concatenate(rows_eq), np.concatenate(cols_eq))),
    shape=(n_eq, n_vars),
)
b_eq = np.zeros(n_eq, dtype=np.float64)

# Inequality constraints:
# 1) For each segment u: sum_{z, a out of u} f_{a, z} <= seg_cap[u]
# 2) Time budget: sum_u w_kin[u] * sum_{z, a out of u} f_{a, z} <= 317960000.0 / 86400.0
rows_ub, cols_ub, vals_ub = [], [], []
for z in range(K):
    base = z * m_man
    rows_ub.append(u_of_a)
    cols_ub.append(base + np.arange(m_man))
    vals_ub.append(np.ones(m_man))
    # time budget row = n_seg
    rows_ub.append(np.full(m_man, n_seg))
    cols_ub.append(base + np.arange(m_man))
    vals_ub.append(w_kin[u_of_a])

A_ub = sp.csr_matrix(
    (np.concatenate(vals_ub), (np.concatenate(rows_ub), np.concatenate(cols_ub))),
    shape=(n_seg + 1, n_vars),
)
B_comp = 317960000.0
b_ub = np.append(seg_cap, B_comp / 86400.0)

print(f"Built MCF-LP in {time.time()-t0:.2f}s: vars={n_vars}, eq={n_eq}, ub={n_seg+1}", flush=True)
t1 = time.time()
res = linprog(c, A_ub=A_ub, b_ub=b_ub, A_eq=A_eq, b_eq=b_eq, bounds=(0, None), method="highs-ipm")
print(f"Solved in {time.time()-t1:.2f}s: status={res.status} ({res.message})", flush=True)

cmax_mcf = float(-res.fun) if res.success else None
summary = {
    "graph": "data_10pct (16069 segments, 43003 maneuvers)",
    "method": f"Multi-Commodity Flow LP (HiGHS, K={K} destination zones, free rerouting allowed)",
    "B_comp_veh_sec": B_comp,
    "C_max_free_Little_law": 1226224.5,
    "C_max_MCF_LP": round(cmax_mcf, 1) if cmax_mcf else None,
    "achieved_jalota_v2_bp_pd": 408136,
    "achieved_UE": 383992,
    "solve_sec": round(time.time() - t1, 2),
}
with open(OUT_JSON, "w") as f:
    json.dump(summary, f, indent=2)
print(f"C_max_MCF_LP={cmax_mcf}")
