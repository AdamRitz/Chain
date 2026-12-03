"""Choose ordinary nodes for transaction submission as committees change."""
import re
import threading
import time


class IngressStatisticsExpired(RuntimeError):
    pass


class OrdinaryIngress:
    def __init__(self, nodes, preferred, *, max_age=5, clock=time.monotonic):
        self.nodes, self.clock, self.max_age = nodes, clock, max_age
        self.names = [node['id'] for node in nodes]
        self.preferred = [self.names.index(name) for name in preferred]
        self.count = len(self.preferred)
        self.lock = threading.Lock()
        self.targets, self.excluded, self.failed = [], set(), {}
        self.updated, self.history, self.history_dropped = None, [], 0
        self.graph_committee = None

    def _Choose(self, now):
        self.failed = {index: until for index, until in self.failed.items() if until > now}
        excluded = self.excluded | self.failed.keys()
        # Preserve positions: each wallet hashes to a position, and a departing
        # node is replaced there without moving wallets owned by other nodes.
        selected = [index if index not in excluded else None for index in self.targets]
        selected.extend([None] * (self.count-len(selected)))
        for index in dict.fromkeys([*self.preferred, *range(len(self.nodes))]):
            if None not in selected:
                break
            if index not in excluded and index not in selected:
                selected[selected.index(None)] = index
        self.targets = [index for index in selected if index is not None]

    def _CheckGraph(self, committee):
        if committee == self.graph_committee:
            return
        ordinary = set(self.names) - committee
        if not ordinary:
            raise RuntimeError('No ordinary nodes remain outside the current committee')
        edges = {node['id']: set(node['neighbors']) & ordinary for node in self.nodes if node['id'] in ordinary}
        reached, pending = set(), [min(ordinary)]
        while pending:
            node = pending.pop()
            if node not in reached:
                reached.add(node)
                pending.extend(edges[node] - reached)
        if reached != ordinary:
            raise RuntimeError('Ordinary transaction graph is disconnected; prepare a plan with more peer connections')
        self.graph_committee = committee

    def Update(self, rows):
        if len(rows) != len(self.nodes):
            raise ValueError('Committee statistics must cover every node')
        identities, current, following, epochs = {}, set(), set(), set()
        for index, row in enumerate(rows):
            state = row.get('vdf', {})
            key = state.get('public_key', '')
            if not state.get('enabled') or not re.fullmatch('[0-9a-f]{64}', key) or key in identities:
                raise ValueError('Ordinary ingress requires distinct consensus identities for every node')
            identities[key] = index
            members = state.get('producers', [])
            if not members or len(members) > 5 or len(set(members)) != len(members):
                raise ValueError('Invalid current committee in node statistics')
            current.update(members)
            if state.get('election_frozen'):
                upcoming = state.get('next_producers', [])
                if not upcoming or len(upcoming) > 5 or len(set(upcoming)) != len(upcoming):
                    raise ValueError('Invalid frozen next committee in node statistics')
                following.update(upcoming)
            epoch = state.get('epoch')
            if type(epoch) is not int or epoch < 0:
                raise ValueError('Invalid committee epoch in node statistics')
            epochs.add(epoch)
        if not (current | following) <= identities.keys():
            raise ValueError('A committee identity is missing from the test inventory')
        committee = {self.names[identities[key]] for key in current}
        now = self.clock()
        with self.lock:
            self._CheckGraph(committee)
            self.excluded = {identities[key] for key in current | following}
            self._Choose(now)
            if not self.targets:
                raise RuntimeError('No ordinary ingress outside the current and frozen next committees')
            self.updated = now
            record = {'epochs': sorted(epochs), 'committee': sorted(committee),
                      'excluded': sorted(self.names[index] for index in self.excluded),
                      'targets': [self.names[index] for index in self.targets]}
            if not self.history or any(record[key] != self.history[-1][key] for key in record):
                record['time'] = now
                if len(self.history) >= 4096:
                    self.history.pop(0)
                    self.history_dropped += 1
                self.history.append(record)

    def Targets(self):
        now = self.clock()
        with self.lock:
            if self.updated is None or now - self.updated > self.max_age:
                raise IngressStatisticsExpired('Committee statistics are too old to choose an ordinary ingress')
            self._Choose(now)
            if not self.targets:
                raise RuntimeError('No reachable ordinary transaction ingress')
            return tuple(self.targets)

    def Failed(self, index):
        with self.lock:
            self.failed[index] = self.clock() + 5
            self._Choose(self.clock())

    def Describe(self):
        with self.lock:
            return {'exclude_committee': True, 'target_count': self.count,
                    'history': list(self.history), 'history_dropped': self.history_dropped}
