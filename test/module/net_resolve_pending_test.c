#include "../../lib/net.c"
#include <assert.h>

int main(void) {
    NetResolve cancelled = {.pid = 42, .cancelled = 1};
    NetResolve active = {.pid = 42};
    NetResolve other = {.pid = 43};
    NetState ns = {0};
    int inflight = -1;

    ns.in_flight = &cancelled;
    assert(net_resolve_find_pending(&ns, 42, &inflight) == NULL);

    ns.resolve_queue = &active;
    assert(net_resolve_find_pending(&ns, 42, &inflight) == &active);
    assert(inflight == 0);

    ns.resolve_queue = NULL;
    cancelled.next = &other;
    other.next = &active;
    assert(net_resolve_find_pending(&ns, 42, &inflight) == &active);
    assert(inflight == 1);
    assert(net_resolve_find_pending(&ns, 43, &inflight) == &other);
    return 0;
}
