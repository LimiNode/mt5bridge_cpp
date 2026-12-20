# Dispatch implementation guide

This directory owns durable journal storage and one-shot dispatch orchestration.
It must not expose a public side-effect API or call `order_send` directly.
Private headers stay beside their implementation files. Dispatch code may use
public reconciliation contracts and narrow trade transport seams, but must not
own CPython interpreter lifecycle.

Private manager preparation and dispatch hold the account lease capability
across the complete eligibility scan and durable admission. The production
Windows capability is serialized in-process; same-thread nesting is required
by B3D -> B3B verification. In the manager path acquire the account capability
before journal file locks, release file locks before transport, and never
re-enter the manager from a transport callback. Each manager/journal instance
still belongs to one caller lane; sharing a lease is not permission to share
mutable owner state concurrently. Do not hold one account capability while
acquiring another account's capability.

`typed_managed_open_validation` is a pure numeric/policy check of explicitly
supplied, unauthenticated metadata. Its candidate is not sealed source evidence,
ownership, a journal binding, or dispatch permission. The runtime-owned factory
supplies sealed collector observations; the pure candidate alone must never
enter manager admission. Retain the binding's unit (legacy whole lots or
exact nanolots) and reuse B2 exact conversion. Never use a B2 step count
as an owner quantity.

`typed_managed_open_binding` is a bounded private historical codec inside the
existing journal payload, not source authority. Preserve exact typed bytes
from creation, reject typed/legacy CAS upgrades/downgrades and unknown versions,
and retain the existing legal baseline-only descriptor rebase before dispatch.
Journal v7 stores explicit request encoding; v1-v6 bytes always remain opaque.
Do not classify durable encoding by payload prefix. The legacy manager rejects
typed raw input and recovery before admission. Only a fresh checked manager
scope authorizes typed submission; historical recovery never restores it.
All interacting managers for an account must share one stable journal directory;
fencing tokens from independent directories are not comparable authority.
