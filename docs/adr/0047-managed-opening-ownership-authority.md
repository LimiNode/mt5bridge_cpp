# ADR-0047: ownership of one isolated managed position

Date: 2026-12-20. Status: proposed for the bounded TradeManager candidate.
This is the decision derived from the #82 proposal, renumbered because #78
already uses 0045 for a historical readiness inventory. ADR-0046 covers the
earlier OPEN restart seam.

## Decision

One active TradeId per AccountKey in one shared stable journal directory.
The Windows lease is exclusive in that namespace, **not across directories**.
No MT5 magic, symbol, comment or standalone position snapshot grants ownership.
This slice accepts only an isolated position with a complete entry/exit history.
Mixed netting, competing positions on the symbol, unbound exits and INOUT are
conflicts. No mechanism here permits a reversal.

1. The OPEN result binds an order and an anchor deal. Under the account fence,
   B3A stores each exact entry ticket once. The B3B verifier independently
   checks the complete history and the immutable result-source revision.
   B3C publishes the cumulative allocation. Only the exact current B3D proof
   permits that quantity to enter the managed journal. A prior prefix is
   never additive. The new typed source may be in the worker's reconciling
   phase: the original result, binding and source revision are immutable.
   No cross-process observation revision is treated as a local clock.
2. A published entry without the matching journal CAS does not grant CLOSE.
   Recovery observes again and republishes idempotently. A partial can only
   grow on strictly new cumulative execution or finalize a proved remainder.
   Missing or corrupt evidence prevents further trading.
3. Before a reduction, rejoin every current opening fact and every committed
   exit to broker history. Compare the exact remainder and side to one
   POSITION_IDENTIFIER. A service ticket change is allowed **before** preparing
   the next operation. The sealed request then fixes the current POSITION_TICKET
   and the second read must still agree. Buy opens sell to close and vice versa.
4. A CLOSE is another OperationId in the same journal. The typed envelope
   retains the source revision, allocation frontier, digest, position ID,
   ticket and pre-operation remainder. The digest is a cross-check, not an
   authenticator. Version 9 adds sorted exit ticket, nanolot and time triples
   to the **same CAS** as the cumulative settlement. Earlier exit facts cannot
   be removed or changed. Every exit must be OUT, bound to the CLOSE order,
   exact opposite side and present in the current complete window. The
   position must agree with the resulting balance. This is the consumption
   ledger; a second mutable position database would add a crash boundary.
5. A rejection consumes nothing. An unresolved send blocks subsequent
   operations without retries. A fully consumed trade allows another TradeId
   only after confirming absence of its position. Subsequent independent
   positions on that symbol do not become part of the closed trade.

## Qualification boundary

The ordinary Windows session test uses real CPython and a file-backed fake
terminal. It exercises BUY/SELL and isolated netting/hedging, ticket change,
full and partial reductions, missing source files, ticket substitution,
external mutations, late history, ambiguous transport and process termination.
Observations are not an atomic transaction with a broker. External writers
can race the last read. A stable directory and exclusive account usage are
operational prerequisites. A result lost before ticket binding is not
recreated by guessing from a matching position; it requires intervention.
