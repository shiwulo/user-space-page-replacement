"""Finite schedules for the proposed /dev/upager protocol. No device access."""


def missed(wake):
    failures = []
    for i in range(4):
        order = ['register', 'check', 'sleep']
        order.insert(i, 'enqueue')
        registered = queued = ready = woken = False
        for op in order:
            if op == 'register':
                registered = True
            if op == 'check':
                ready = queued
            if op == 'enqueue':
                queued = True
                woken = wake and registered
        if queued and not (ready or woken):
            failures.append(order)
    return failures


def lost_status(defer_ack):
    failures = []
    for copied in (False, True):
        for concurrent in (False, True):
            snapshot = 1
            cursor = 0 if defer_ack else snapshot
            current = snapshot + int(concurrent)
            if defer_ack and copied:
                cursor = snapshot
            if current == cursor and (not copied or concurrent):
                failures.append((copied, concurrent))
    return failures


def timer(stream, batch, expiry=3):
    # One tick per dispatch. Check after each batch and when the queue empties.
    return next(t for t in range(expiry, stream + 1) if t == stream or t % batch == 0)


if __name__ == '__main__':
    streams = (8, 64, 1024)
    for fixed in (False, True):
        times = [timer(s, 4 if fixed else s) for s in streams]
        observed = (len(missed(fixed)), len(lost_status(fixed)), times)
        expected = (0, 0, [4, 4, 4]) if fixed else (2, 1, list(streams))
        print('proposed changes' if fixed else 'baseline assumptions', observed)
        if observed != expected:
            raise SystemExit('unexpected schedule outcome')
