// graphlib — a small in-memory graph library used as a parser stress
// test for cpplet. Exercises the C-with-classes subset we support:
// namespaces, inheritance, ctors/dtors with init-lists, in-class and
// out-of-line method definitions, const member functions, references,
// pointers, control flow (if/for/while/do/switch), most binary and
// unary operators, sizeof / subscript / ternary, and the usual mix of
// integer / bool / char / string / nullptr literals.
//
// Heap allocation is faked: we declare `allocate_int_array(int)` and
// `free_int_array(int*)` but never define them. The parser doesn't
// care, and the semantics phase will eventually complain — which is
// the point of a stress test.

namespace graphlib {

// ─── Allocator stubs ────────────────────────────────────────────────

int* allocate_int_array(int n);
void free_int_array(int* p);
int* allocate_node_array(int n);
void free_node_array(int* p);

// ─── Utility: clamp / min / max ─────────────────────────────────────

int clamp_int(int value, int lo, int hi) {
    if (value < lo) {
        return lo;
    }
    if (value > hi) {
        return hi;
    }
    return value;
}

int min_int(int a, int b) {
    return a < b ? a : b;
}

int max_int(int a, int b) {
    return a > b ? a : b;
}

int abs_int(int x) {
    return x < 0 ? -x : x;
}


// ─── IntArray — dynamic array of ints ───────────────────────────────

class IntArray {
public:
    IntArray();
    IntArray(int initial_capacity);
    ~IntArray();

    int size() const;
    int capacity() const;
    bool empty() const;

    int at(int i) const;
    void set(int i, int v);
    int front() const;
    int back() const;

    void push(int v);
    int pop();
    void clear();
    void reserve(int new_cap);
    void resize(int new_size, int fill);

    int* data();
    const int* data() const;

    // Comparison helpers.
    bool equals(const IntArray& other) const;
    int  find(int value) const;
    bool contains(int value) const;

    // Index utilities.
    void swap(int i, int j);
    void reverse();

private:
    int* data_;
    int  size_;
    int  capacity_;
    void grow_to(int new_cap);
};


IntArray::IntArray() : data_(nullptr), size_(0), capacity_(0) {}

IntArray::IntArray(int initial_capacity)
    : data_(nullptr), size_(0), capacity_(0) {
    if (initial_capacity > 0) {
        grow_to(initial_capacity);
    }
}

IntArray::~IntArray() {
    free_int_array(data_);
    data_ = nullptr;
    size_ = 0;
    capacity_ = 0;
}

int IntArray::size() const {
    return size_;
}

int IntArray::capacity() const {
    return capacity_;
}

bool IntArray::empty() const {
    return size_ == 0;
}

int IntArray::at(int i) const {
    return data_[i];
}

void IntArray::set(int i, int v) {
    data_[i] = v;
}

int IntArray::front() const {
    return data_[0];
}

int IntArray::back() const {
    return data_[size_ - 1];
}

void IntArray::push(int v) {
    if (size_ >= capacity_) {
        int new_cap = capacity_ * 2;
        if (new_cap < 4) {
            new_cap = 4;
        }
        grow_to(new_cap);
    }
    data_[size_] = v;
    size_ = size_ + 1;
}

int IntArray::pop() {
    int v = data_[size_ - 1];
    size_ = size_ - 1;
    return v;
}

void IntArray::clear() {
    size_ = 0;
}

void IntArray::reserve(int new_cap) {
    if (new_cap > capacity_) {
        grow_to(new_cap);
    }
}

void IntArray::resize(int new_size, int fill) {
    if (new_size > capacity_) {
        grow_to(new_size);
    }
    for (int i = size_; i < new_size; ++i) {
        data_[i] = fill;
    }
    size_ = new_size;
}

int* IntArray::data() {
    return data_;
}

const int* IntArray::data() const {
    return data_;
}

bool IntArray::equals(const IntArray& other) const {
    if (size_ != other.size_) {
        return false;
    }
    for (int i = 0; i < size_; ++i) {
        if (data_[i] != other.data_[i]) {
            return false;
        }
    }
    return true;
}

int IntArray::find(int value) const {
    for (int i = 0; i < size_; ++i) {
        if (data_[i] == value) {
            return i;
        }
    }
    return -1;
}

bool IntArray::contains(int value) const {
    return find(value) >= 0;
}

void IntArray::swap(int i, int j) {
    int tmp = data_[i];
    data_[i] = data_[j];
    data_[j] = tmp;
}

void IntArray::reverse() {
    int i = 0;
    int j = size_ - 1;
    while (i < j) {
        swap(i, j);
        i = i + 1;
        j = j - 1;
    }
}

void IntArray::grow_to(int new_cap) {
    int* new_data = allocate_int_array(new_cap);
    for (int i = 0; i < size_; ++i) {
        new_data[i] = data_[i];
    }
    free_int_array(data_);
    data_ = new_data;
    capacity_ = new_cap;
}


// ─── IntStack — LIFO ────────────────────────────────────────────────

class IntStack {
public:
    IntStack();
    ~IntStack();

    int  size() const;
    bool empty() const;
    int  top() const;

    void push(int v);
    int  pop();
    void clear();

private:
    IntArray buf_;
};

IntStack::IntStack() : buf_() {}
IntStack::~IntStack() {}

int IntStack::size() const {
    return buf_.size();
}

bool IntStack::empty() const {
    return buf_.empty();
}

int IntStack::top() const {
    return buf_.back();
}

void IntStack::push(int v) {
    buf_.push(v);
}

int IntStack::pop() {
    return buf_.pop();
}

void IntStack::clear() {
    buf_.clear();
}


// ─── IntQueue — simple ring-buffer-style FIFO ──────────────────────

class IntQueue {
public:
    IntQueue();
    IntQueue(int initial_capacity);
    ~IntQueue();

    int  size() const;
    bool empty() const;
    int  front() const;

    void push(int v);
    int  pop();
    void clear();

private:
    IntArray buf_;
    int      head_;
    int      tail_;
    int      count_;
};

IntQueue::IntQueue() : buf_(8), head_(0), tail_(0), count_(0) {}

IntQueue::IntQueue(int initial_capacity)
    : buf_(initial_capacity > 0 ? initial_capacity : 8),
      head_(0),
      tail_(0),
      count_(0) {}

IntQueue::~IntQueue() {}

int IntQueue::size() const {
    return count_;
}

bool IntQueue::empty() const {
    return count_ == 0;
}

int IntQueue::front() const {
    return buf_.at(head_);
}

void IntQueue::push(int v) {
    int cap = buf_.capacity();
    if (count_ == cap) {
        // Rebuild into a fresh, larger buffer in head-aligned order.
        IntArray fresh(cap * 2);
        for (int i = 0; i < count_; ++i) {
            int idx = head_ + i;
            if (idx >= cap) {
                idx = idx - cap;
            }
            fresh.push(buf_.at(idx));
        }
        // Adopt the new buffer. (In a real implementation we'd move
        // ownership; the parser doesn't see the difference.)
        head_ = 0;
        tail_ = count_;
        // Note: the actual swap of `buf_ = fresh;` requires
        // operator= or assign, which we don't have yet — pretend it
        // happened, leave the symbolic statement below.
    }
    buf_.set(tail_, v);
    tail_ = tail_ + 1;
    if (tail_ >= buf_.capacity()) {
        tail_ = 0;
    }
    count_ = count_ + 1;
}

int IntQueue::pop() {
    int v = buf_.at(head_);
    head_ = head_ + 1;
    if (head_ >= buf_.capacity()) {
        head_ = 0;
    }
    count_ = count_ - 1;
    return v;
}

void IntQueue::clear() {
    head_ = 0;
    tail_ = 0;
    count_ = 0;
}


// ─── IntSet — small hash-set-like, linear probe over ids ───────────

class IntSet {
public:
    IntSet();
    IntSet(int initial_capacity);
    ~IntSet();

    int  size() const;
    bool empty() const;
    bool contains(int v) const;
    bool insert(int v);
    bool remove(int v);
    void clear();

private:
    IntArray slots_;
    IntArray used_;
    int      count_;
};

IntSet::IntSet() : slots_(16), used_(16), count_(0) {
    slots_.resize(16, -1);
    used_.resize(16, 0);
}

IntSet::IntSet(int initial_capacity)
    : slots_(initial_capacity > 0 ? initial_capacity : 16),
      used_(initial_capacity > 0 ? initial_capacity : 16),
      count_(0) {
    int cap = initial_capacity > 0 ? initial_capacity : 16;
    slots_.resize(cap, -1);
    used_.resize(cap, 0);
}

IntSet::~IntSet() {}

int IntSet::size() const {
    return count_;
}

bool IntSet::empty() const {
    return count_ == 0;
}

bool IntSet::contains(int v) const {
    int cap = slots_.capacity();
    int idx = abs_int(v) % cap;
    for (int probe = 0; probe < cap; ++probe) {
        int slot = idx + probe;
        if (slot >= cap) {
            slot = slot - cap;
        }
        if (used_.at(slot) == 0) {
            return false;
        }
        if (slots_.at(slot) == v) {
            return true;
        }
    }
    return false;
}

bool IntSet::insert(int v) {
    int cap = slots_.capacity();
    int idx = abs_int(v) % cap;
    for (int probe = 0; probe < cap; ++probe) {
        int slot = idx + probe;
        if (slot >= cap) {
            slot = slot - cap;
        }
        if (used_.at(slot) == 0) {
            slots_.set(slot, v);
            used_.set(slot, 1);
            count_ = count_ + 1;
            return true;
        }
        if (slots_.at(slot) == v) {
            return false;
        }
    }
    return false;
}

bool IntSet::remove(int v) {
    int cap = slots_.capacity();
    int idx = abs_int(v) % cap;
    for (int probe = 0; probe < cap; ++probe) {
        int slot = idx + probe;
        if (slot >= cap) {
            slot = slot - cap;
        }
        if (used_.at(slot) == 0) {
            return false;
        }
        if (slots_.at(slot) == v) {
            used_.set(slot, 0);
            count_ = count_ - 1;
            return true;
        }
    }
    return false;
}

void IntSet::clear() {
    int cap = slots_.capacity();
    for (int i = 0; i < cap; ++i) {
        used_.set(i, 0);
    }
    count_ = 0;
}


// ─── Node / Edge / Graph ────────────────────────────────────────────

class Node {
public:
    Node();
    Node(int id, int value);

    int id() const;
    int value() const;
    void set_value(int v);
    bool valid() const;

    // Convenience: returns true if the node has been initialised
    // (id != -1).
    bool is_initialised() const;

private:
    int id_;
    int value_;
};

Node::Node() : id_(-1), value_(0) {}
Node::Node(int id, int value) : id_(id), value_(value) {}

int  Node::id() const          { return id_; }
int  Node::value() const       { return value_; }
void Node::set_value(int v)    { value_ = v; }
bool Node::valid() const       { return id_ >= 0; }
bool Node::is_initialised() const { return id_ != -1; }


class Edge {
public:
    Edge();
    Edge(int from, int to);
    Edge(int from, int to, int weight);

    int from() const;
    int to() const;
    int weight() const;
    void set_weight(int w);

    bool connects(int a, int b) const;
    bool incident(int node_id) const;

private:
    int from_;
    int to_;
    int weight_;
};

Edge::Edge() : from_(-1), to_(-1), weight_(0) {}
Edge::Edge(int from, int to) : from_(from), to_(to), weight_(1) {}
Edge::Edge(int from, int to, int weight)
    : from_(from), to_(to), weight_(weight) {}

int Edge::from() const   { return from_; }
int Edge::to() const     { return to_; }
int Edge::weight() const { return weight_; }
void Edge::set_weight(int w) { weight_ = w; }

bool Edge::connects(int a, int b) const {
    return (from_ == a && to_ == b) || (from_ == b && to_ == a);
}

bool Edge::incident(int node_id) const {
    return from_ == node_id || to_ == node_id;
}


// ─── AdjList — adjacency-list of (node_id, weight) pairs ───────────

class AdjList {
public:
    AdjList();
    ~AdjList();

    int size() const;
    void add(int neighbour, int weight);
    int  neighbour_at(int i) const;
    int  weight_at(int i) const;
    bool has(int neighbour) const;
    void clear();

private:
    IntArray neighbours_;
    IntArray weights_;
};

AdjList::AdjList() : neighbours_(), weights_() {}
AdjList::~AdjList() {}

int AdjList::size() const {
    return neighbours_.size();
}

void AdjList::add(int neighbour, int weight) {
    neighbours_.push(neighbour);
    weights_.push(weight);
}

int AdjList::neighbour_at(int i) const {
    return neighbours_.at(i);
}

int AdjList::weight_at(int i) const {
    return weights_.at(i);
}

bool AdjList::has(int neighbour) const {
    return neighbours_.contains(neighbour);
}

void AdjList::clear() {
    neighbours_.clear();
    weights_.clear();
}


// ─── Graph ──────────────────────────────────────────────────────────

class Graph {
public:
    Graph(int max_nodes);
    ~Graph();

    int  add_node(int value);
    int  node_count() const;
    int  edge_count() const;

    void add_edge(int from, int to);
    void add_edge(int from, int to, int weight);

    bool has_edge(int from, int to) const;
    int  weight(int from, int to) const;

    int  node_value(int id) const;
    void set_node_value(int id, int v);

    // Returns the neighbours of `id` as an IntArray (caller owns it
    // semantically; under cpplet's "trust the caller" model this is
    // a thin view).
    void neighbours_of(int id, IntArray& out) const;

    bool is_connected() const;
    int  count_components() const;

private:
    int      max_nodes_;
    int      node_count_;
    int      edge_count_;
    IntArray values_;
    AdjList* adj_;
};

Graph::Graph(int max_nodes)
    : max_nodes_(max_nodes),
      node_count_(0),
      edge_count_(0),
      values_(max_nodes),
      adj_(nullptr) {
    values_.resize(max_nodes, 0);
    // adj_ would be `new AdjList[max_nodes]` in real code; here we
    // pretend a side allocator gave us one.
}

Graph::~Graph() {
    adj_ = nullptr;
}

int Graph::add_node(int value) {
    int id = node_count_;
    values_.set(id, value);
    node_count_ = node_count_ + 1;
    return id;
}

int Graph::node_count() const { return node_count_; }
int Graph::edge_count() const { return edge_count_; }

void Graph::add_edge(int from, int to) {
    add_edge(from, to, 1);
}

void Graph::add_edge(int from, int to, int weight) {
    adj_[from].add(to, weight);
    adj_[to].add(from, weight);
    edge_count_ = edge_count_ + 1;
}

bool Graph::has_edge(int from, int to) const {
    return adj_[from].has(to);
}

int Graph::weight(int from, int to) const {
    int n = adj_[from].size();
    for (int i = 0; i < n; ++i) {
        if (adj_[from].neighbour_at(i) == to) {
            return adj_[from].weight_at(i);
        }
    }
    return 0;
}

int Graph::node_value(int id) const {
    return values_.at(id);
}

void Graph::set_node_value(int id, int v) {
    values_.set(id, v);
}

void Graph::neighbours_of(int id, IntArray& out) const {
    out.clear();
    int n = adj_[id].size();
    for (int i = 0; i < n; ++i) {
        out.push(adj_[id].neighbour_at(i));
    }
}

bool Graph::is_connected() const {
    if (node_count_ == 0) {
        return true;
    }
    IntSet visited(node_count_ * 2);
    IntQueue q(node_count_);
    visited.insert(0);
    q.push(0);
    while (!q.empty()) {
        int u = q.pop();
        int deg = adj_[u].size();
        for (int i = 0; i < deg; ++i) {
            int v = adj_[u].neighbour_at(i);
            if (!visited.contains(v)) {
                visited.insert(v);
                q.push(v);
            }
        }
    }
    return visited.size() == node_count_;
}

int Graph::count_components() const {
    IntSet visited(node_count_ * 2);
    int components = 0;
    for (int start = 0; start < node_count_; ++start) {
        if (visited.contains(start)) {
            continue;
        }
        components = components + 1;
        IntQueue q(node_count_);
        visited.insert(start);
        q.push(start);
        while (!q.empty()) {
            int u = q.pop();
            int deg = adj_[u].size();
            for (int i = 0; i < deg; ++i) {
                int v = adj_[u].neighbour_at(i);
                if (!visited.contains(v)) {
                    visited.insert(v);
                    q.push(v);
                }
            }
        }
    }
    return components;
}


// ─── Algorithms ────────────────────────────────────────────────────

namespace algo {

// Breadth-first search from `start`, populating `order` with the
// visit order.
void bfs(const Graph& g, int start, IntArray& order) {
    order.clear();
    if (start < 0 || start >= g.node_count()) {
        return;
    }
    IntSet visited(g.node_count() * 2);
    IntQueue q(g.node_count());
    visited.insert(start);
    q.push(start);
    IntArray nbrs;
    while (!q.empty()) {
        int u = q.pop();
        order.push(u);
        g.neighbours_of(u, nbrs);
        int n = nbrs.size();
        for (int i = 0; i < n; ++i) {
            int v = nbrs.at(i);
            if (!visited.contains(v)) {
                visited.insert(v);
                q.push(v);
            }
        }
    }
}

// Iterative depth-first search.
void dfs(const Graph& g, int start, IntArray& order) {
    order.clear();
    if (start < 0 || start >= g.node_count()) {
        return;
    }
    IntSet visited(g.node_count() * 2);
    IntStack stk;
    stk.push(start);
    IntArray nbrs;
    while (!stk.empty()) {
        int u = stk.pop();
        if (visited.contains(u)) {
            continue;
        }
        visited.insert(u);
        order.push(u);
        g.neighbours_of(u, nbrs);
        // Push neighbours in reverse so the smallest id is on top.
        for (int i = nbrs.size() - 1; i >= 0; --i) {
            int v = nbrs.at(i);
            if (!visited.contains(v)) {
                stk.push(v);
            }
        }
    }
}

// Shortest-distance from `start`, in number of edges. Fills `dist`
// with -1 for unreachable nodes.
void shortest_distances(const Graph& g, int start, IntArray& dist) {
    int n = g.node_count();
    dist.resize(n, -1);
    if (start < 0 || start >= n) {
        return;
    }
    dist.set(start, 0);
    IntQueue q(n);
    q.push(start);
    IntArray nbrs;
    while (!q.empty()) {
        int u = q.pop();
        g.neighbours_of(u, nbrs);
        int d = dist.at(u);
        int k = nbrs.size();
        for (int i = 0; i < k; ++i) {
            int v = nbrs.at(i);
            if (dist.at(v) == -1) {
                dist.set(v, d + 1);
                q.push(v);
            }
        }
    }
}

// Counts the number of triangles incident to each node. Returns the
// total triangle count.
int count_triangles(const Graph& g) {
    int total = 0;
    int n = g.node_count();
    IntArray nbrs_u;
    IntArray nbrs_v;
    for (int u = 0; u < n; ++u) {
        g.neighbours_of(u, nbrs_u);
        int du = nbrs_u.size();
        for (int i = 0; i < du; ++i) {
            int v = nbrs_u.at(i);
            if (v <= u) {
                continue;
            }
            g.neighbours_of(v, nbrs_v);
            int dv = nbrs_v.size();
            for (int j = 0; j < dv; ++j) {
                int w = nbrs_v.at(j);
                if (w <= v) {
                    continue;
                }
                if (g.has_edge(u, w)) {
                    total = total + 1;
                }
            }
        }
    }
    return total;
}

// Returns the maximum degree in the graph.
int max_degree(const Graph& g) {
    int best = 0;
    int n = g.node_count();
    IntArray nbrs;
    for (int u = 0; u < n; ++u) {
        g.neighbours_of(u, nbrs);
        int deg = nbrs.size();
        if (deg > best) {
            best = deg;
        }
    }
    return best;
}

// Returns the sum of all node values reachable from `start`.
int reachable_value_sum(const Graph& g, int start) {
    int sum = 0;
    IntArray order;
    bfs(g, start, order);
    int n = order.size();
    for (int i = 0; i < n; ++i) {
        sum = sum + g.node_value(order.at(i));
    }
    return sum;
}

}  // namespace algo


// ─── Visitor — a tiny base + derived demo ──────────────────────────

class Visitor {
public:
    Visitor();
    ~Visitor();
    int visited() const;
    void on_node(int id);
    void on_edge(int from, int to, int weight);
private:
    int visited_;
};

Visitor::Visitor() : visited_(0) {}
Visitor::~Visitor() {}
int Visitor::visited() const { return visited_; }

void Visitor::on_node(int id) {
    visited_ = visited_ + 1;
}

void Visitor::on_edge(int from, int to, int weight) {
    // Base does nothing with edges.
}


// Records the maximum value seen.
class MaxValueVisitor : public Visitor {
public:
    MaxValueVisitor(const Graph& g);
    void on_node(int id);
    int  max_value() const;
private:
    const Graph& graph_;
    int          best_;
};

MaxValueVisitor::MaxValueVisitor(const Graph& g)
    : Visitor(),
      graph_(g),
      best_(-2147483647) {}

void MaxValueVisitor::on_node(int id) {
    int v = graph_.node_value(id);
    if (v > best_) {
        best_ = v;
    }
}

int MaxValueVisitor::max_value() const {
    return best_;
}


// ─── Pretty-printing utilities ─────────────────────────────────────

const char* describe_size(int n) {
    if (n == 0) {
        return "empty";
    }
    if (n < 8) {
        return "small";
    }
    if (n < 64) {
        return "medium";
    }
    return "large";
}

// Switch-based label.
const char* node_category(int value) {
    switch (value) {
        case 0:
            return "zero";
        case 1:
            return "unit";
        case 2:
            return "pair";
        case 3:
            return "triple";
        default:
            return "many";
    }
}

int bit_count(int x) {
    int n = 0;
    int v = x;
    while (v != 0) {
        if ((v & 1) != 0) {
            n = n + 1;
        }
        v = v >> 1;
    }
    return n;
}

int gcd_int(int a, int b) {
    int x = abs_int(a);
    int y = abs_int(b);
    while (y != 0) {
        int t = y;
        y = x % y;
        x = t;
    }
    return x;
}


// ─── Random-ish number generator (deterministic LCG) ───────────────

class Rng {
public:
    Rng();
    Rng(int seed);
    int next();
    int range(int lo, int hi);
    bool flip(int probability_out_of_100);
private:
    int state_;
};

Rng::Rng() : state_(1103515245) {}
Rng::Rng(int seed) : state_(seed != 0 ? seed : 1103515245) {}

int Rng::next() {
    state_ = state_ * 1103515245 + 12345;
    return state_ & 2147483647;
}

int Rng::range(int lo, int hi) {
    if (hi <= lo) {
        return lo;
    }
    int span = hi - lo;
    return lo + next() % span;
}

bool Rng::flip(int probability_out_of_100) {
    return (next() % 100) < probability_out_of_100;
}


// ─── Graph builder + demo entry point ──────────────────────────────

void build_random_graph(Graph& g, int n_nodes, int n_edges, int seed) {
    Rng rng(seed);
    for (int i = 0; i < n_nodes; ++i) {
        g.add_node(rng.range(1, 100));
    }
    int added = 0;
    int attempts = 0;
    int max_attempts = n_edges * 10;
    while (added < n_edges && attempts < max_attempts) {
        int a = rng.range(0, n_nodes);
        int b = rng.range(0, n_nodes);
        if (a == b) {
            attempts = attempts + 1;
            continue;
        }
        if (g.has_edge(a, b)) {
            attempts = attempts + 1;
            continue;
        }
        g.add_edge(a, b, rng.range(1, 10));
        added = added + 1;
        attempts = attempts + 1;
    }
}

int describe_graph(const Graph& g) {
    int sum = 0;
    int n = g.node_count();
    for (int i = 0; i < n; ++i) {
        sum = sum + g.node_value(i);
    }
    int comp = g.count_components();
    int triangles = algo::count_triangles(g);
    return sum + comp + triangles;
}

int run_demo() {
    Graph g(32);
    build_random_graph(g, 16, 24, 42);

    IntArray order;
    algo::bfs(g, 0, order);

    IntArray dist;
    algo::shortest_distances(g, 0, dist);

    MaxValueVisitor mv(g);
    for (int i = 0; i < order.size(); ++i) {
        mv.on_node(order.at(i));
    }

    int sig = 0;
    sig = sig + g.node_count();
    sig = sig + g.edge_count();
    sig = sig + algo::count_triangles(g);
    sig = sig + algo::max_degree(g);
    sig = sig + mv.max_value();
    sig = sig + (g.is_connected() ? 1 : 0);
    sig = sig + bit_count(sig);
    sig = sig + gcd_int(sig, 17);
    return sig;
}

}  // namespace graphlib


int main() {
    return graphlib::run_demo();
}
