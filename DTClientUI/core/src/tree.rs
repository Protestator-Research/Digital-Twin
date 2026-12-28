//! Twin session: node tree built from topics and per-node sample history.
//!
//! [`TwinModel`] is the in-memory model of ONE twin. It is derived only from the MQTT messages that arrive, see
//! [`TwinModel::apply`] for the rules. It does no I/O and has no clock; the caller feeds it messages and reads
//! snapshots ([`TwinModel::nodes`]) and deltas ([`TwinModel::take_changed`]).
//!
//! # Memory bounds
//!
//! A misbehaving publisher must not be able to exhaust the memory of the client:
//!
//! - Samples are stored compactly (time and the classified value or parameters); the DTOs of the UI are built
//!   when [`TwinModel::samples`], [`TwinModel::nodes`] or [`TwinModel::take_changed`] are called.
//! - One sample is bounded. A text value keeps at most [`MAX_TEXT_BYTES`] bytes (a longer one is cut at a
//!   character boundary and ends with `…`, and the allocation is shrunk to the cut text). A function call has
//!   at most [`MAX_PARAMETERS`] parameters whose names have at most [`MAX_PARAMETER_NAME_BYTES`] bytes. The
//!   texts of all parameters of one call share a pool of [`MAX_SAMPLE_TEXT_BYTES`] bytes: the first parameters
//!   keep what they need (each at most [`MAX_TEXT_BYTES`]), a later text is cut to what is left (to an empty
//!   text if less than 3 bytes are left). The heap of one sample is therefore at most
//!   `MAX_PARAMETERS * size_of::<Parameter>() + MAX_PARAMETERS * MAX_PARAMETER_NAME_BYTES +
//!   MAX_SAMPLE_TEXT_BYTES`, about 28 KiB (a plain value sample: at most [`MAX_TEXT_BYTES`]).
//! - A twin retains at most [`MAX_SAMPLES_PER_TWIN`] samples in total. The effective capacity of a node is
//!   the `capacity` given to [`TwinModel::new`], reduced to `MAX_SAMPLES_PER_TWIN / number of nodes` if that is
//!   smaller, but never below [`MIN_SAMPLES_PER_NODE`] (and never above `capacity`). When the capacity shrinks
//!   because nodes were added, the node being written is trimmed at once; all nodes are trimmed when the
//!   retained total exceeds the budget by more than 10 %. `oldest_seq` and `newest_seq` of a
//!   [`SamplePage`] always describe what is retained; `sample_count` still counts every accepted sample.
//! - The bytes held by the retained samples of a twin (each sample counts its own size plus its heap) are
//!   bounded by [`MAX_SAMPLE_BYTES_PER_TWIN`]. When that is exceeded, the node being written drops its oldest
//!   samples first (it keeps at least its newest). If the twin is still over budget, a pass over all nodes drops
//!   the oldest half of every node's samples (at least one stays) and is repeated until the twin is within the
//!   budget or every node is down to one sample. Every trim pass also shrinks the ring buffers. Hard bound:
//!   the budget, or, if larger, number of nodes times the size of one maximal sample (every node keeps its
//!   newest sample), at most about 20 000 x 28 KiB. The slack of a ring buffer that has not been trimmed (up
//!   to its length again) is not counted.
//! - Topics are limited in levels, bytes and number of nodes ([`MAX_LEVELS`], [`MAX_TOPIC_BYTES`], [`MAX_NODES`]).

use std::collections::{HashMap, VecDeque};

use crate::model::{NodeInfo, NodeKind, ParameterDto, SampleDto, SamplePage, ValueType};
use crate::payload::{self, Parameter, Payload, Value};

/// Most nodes a single twin may have. Further new topics are invalid; a publisher cannot exhaust the memory.
pub const MAX_NODES: usize = 20_000;
/// Most levels of a topic below the twin name (the server's limit).
pub const MAX_LEVELS: usize = 16;
/// Longest topic below the twin name in bytes (the server's limit).
pub const MAX_TOPIC_BYTES: usize = 512;
/// Most samples a twin retains in total (see the module documentation).
pub const MAX_SAMPLES_PER_TWIN: usize = 2_000_000;
/// The capacity of a node is never reduced below this by the per-twin budget.
pub const MIN_SAMPLES_PER_NODE: usize = 100;
/// Longest text value that is stored, in bytes; longer ones are cut and end with `…`.
pub const MAX_TEXT_BYTES: usize = 4096;
/// Most parameters of one function payload.
pub const MAX_PARAMETERS: usize = 64;
/// Longest parameter name in bytes.
pub const MAX_PARAMETER_NAME_BYTES: usize = 256;
/// Pool for the text values of all parameters of one function call, in bytes.
pub const MAX_SAMPLE_TEXT_BYTES: usize = 8192;
/// Most bytes (sample sizes plus their heap) the retained samples of a twin hold: 256 MiB.
pub const MAX_SAMPLE_BYTES_PER_TWIN: usize = 256 * 1024 * 1024;
/// Longest text kept in [`TwinModel::last_invalid`], in characters.
pub const MAX_INVALID_TEXT_CHARS: usize = 300;

/// The control topic (exactly one level) on which function registration requests travel.
const REGISTER_FUNCTION: &str = "registerFunction";
/// Last level of a topic that carries the result of a registered function for its parent variable.
const RETURN_LEVEL: &str = "return";

/// What [`TwinModel::apply`] did with a message.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Applied {
    /// A value sample was stored for the variable at `path`.
    Value {
        /// Path of the variable the sample belongs to (for `X/return` this is `X`).
        path: String,
    },
    /// A function call was stored for the function node at `path`.
    Function {
        /// Path of the function node.
        path: String,
    },
    /// The control topic `registerFunction`. No node is created.
    Registration {
        /// True for the empty request the server sends after the initial values ("interface complete").
        empty: bool,
    },
    /// Nothing to do (empty topic).
    Ignored,
    /// The message was rejected and counted, see [`TwinModel::last_invalid`].
    Invalid,
}

/// What a sample holds.
#[derive(Debug)]
enum Content {
    Value(Value),
    Parameters(Vec<Parameter>),
}

/// A stored sample; the DTO is built on demand.
#[derive(Debug)]
struct Sample {
    seq: u64,
    time_ms: i64,
    content: Content,
    /// Bytes this sample counts against the twin's byte budget (its own size plus its heap).
    cost: usize,
}

fn value_heap(value: &Value) -> usize {
    match value {
        Value::Text(s) => s.capacity(),
        Value::BigInteger { digits, .. } => digits.capacity(),
        _ => 0,
    }
}

/// Heap bytes held by a sample's content.
fn heap_bytes(content: &Content) -> usize {
    match content {
        Content::Value(v) => value_heap(v),
        Content::Parameters(ps) => {
            ps.capacity() * std::mem::size_of::<Parameter>()
                + ps.iter()
                    .map(|p| p.name.capacity() + value_heap(&p.value))
                    .sum::<usize>()
        }
    }
}

impl Sample {
    fn dto(&self) -> SampleDto {
        match &self.content {
            Content::Value(v) => SampleDto {
                seq: self.seq,
                time_ms: self.time_ms,
                value: Some(v.to_dto()),
                parameters: None,
            },
            Content::Parameters(ps) => SampleDto {
                seq: self.seq,
                time_ms: self.time_ms,
                value: None,
                parameters: Some(
                    ps.iter()
                        .map(|p| ParameterDto {
                            name: p.name.clone(),
                            value: p.value.to_dto(),
                        })
                        .collect(),
                ),
            },
        }
    }
}

/// Cuts a text to at most `max` bytes at a character boundary (a cut text ends with `…`; with less than 3 bytes
/// of room it becomes empty) and gives the excess allocation back.
fn cut_text(mut text: String, max: usize) -> String {
    if text.len() > max {
        let room = max.saturating_sub('…'.len_utf8());
        if max < '…'.len_utf8() {
            text.clear();
        } else {
            let mut end = room;
            while !text.is_char_boundary(end) {
                end -= 1;
            }
            text.truncate(end);
            text.push('…');
        }
    }
    // `truncate` keeps the allocation, and parsed strings can have slack too
    text.shrink_to_fit();
    text
}

fn bound_text(text: String) -> String {
    cut_text(text, MAX_TEXT_BYTES)
}

fn bound_value(value: Value) -> Value {
    match value {
        Value::Text(t) => Value::Text(bound_text(t)),
        Value::BigInteger { digits, approx } => Value::BigInteger {
            digits: bound_text(digits),
            approx,
        },
        other => other,
    }
}

/// Bounds the parameters of one call: every text to [`MAX_TEXT_BYTES`], all texts together to
/// [`MAX_SAMPLE_TEXT_BYTES`] (the first parameters keep the most), and gives the slack of the allocations back.
fn bound_parameters(parameters: Vec<Parameter>) -> Vec<Parameter> {
    let mut pool = MAX_SAMPLE_TEXT_BYTES;
    let mut out: Vec<Parameter> = parameters
        .into_iter()
        .map(|p| {
            let mut name = p.name;
            name.shrink_to_fit();
            let value = match bound_value(p.value) {
                Value::Text(t) => {
                    let t = cut_text(t, pool);
                    pool -= t.len();
                    Value::Text(t)
                }
                Value::BigInteger { digits, approx } => {
                    let d = cut_text(digits, pool);
                    pool -= d.len();
                    Value::BigInteger { digits: d, approx }
                }
                other => other,
            };
            Parameter { name, value }
        })
        .collect();
    out.shrink_to_fit();
    out
}

/// One node of the tree with its history.
#[derive(Debug)]
struct Node {
    path: String,
    name: String,
    parent: Option<String>,
    kind: NodeKind,
    value_type: Option<ValueType>,
    warning: Option<String>,
    /// Ring buffer, oldest first. The `seq` values are contiguous.
    samples: VecDeque<Sample>,
    /// Total number of accepted samples = `seq` of the newest.
    total: u64,
    /// New or changed since the last `take_changed`.
    dirty: bool,
}

impl Node {
    fn info(&self) -> NodeInfo {
        NodeInfo {
            path: self.path.clone(),
            name: self.name.clone(),
            parent: self.parent.clone(),
            kind: self.kind,
            value_type: if self.kind == NodeKind::Variable {
                self.value_type
            } else {
                None
            },
            latest: self.samples.back().map(Sample::dto),
            sample_count: self.total,
            warning: self.warning.clone(),
        }
    }
}

/// The nodes of one twin. See the module documentation.
#[derive(Debug)]
pub struct TwinModel {
    capacity: usize,
    /// Samples retained over all nodes the twin may hold.
    budget: usize,
    /// Samples retained now, over all nodes.
    retained: usize,
    /// Byte budget of the retained samples and the bytes they hold now.
    max_bytes: usize,
    retained_bytes: usize,
    /// Number of nodes that hold more than one sample (only those can give anything back to the byte budget).
    multi_nodes: usize,
    /// Number of passes over all nodes made to meet the byte budget.
    full_passes: u64,
    /// In creation order, so a parent always comes before its children.
    nodes: Vec<Node>,
    index: HashMap<String, usize>,
    any_dirty: bool,
    invalid: u64,
    last_invalid: Option<String>,
}

impl TwinModel {
    /// Creates an empty model that keeps `capacity` samples per node (at least 1); the oldest are dropped.
    /// [`crate::model::DEFAULT_HISTORY_CAPACITY`] is the usual value.
    pub fn new(capacity: usize) -> Self {
        Self {
            capacity: capacity.max(1),
            budget: MAX_SAMPLES_PER_TWIN,
            retained: 0,
            max_bytes: MAX_SAMPLE_BYTES_PER_TWIN,
            retained_bytes: 0,
            multi_nodes: 0,
            full_passes: 0,
            nodes: Vec::new(),
            index: HashMap::new(),
            any_dirty: false,
            invalid: 0,
            last_invalid: None,
        }
    }

    /// Like [`new`](Self::new) with a smaller per-twin budget, to test the bound without millions of samples.
    #[cfg(test)]
    fn with_budget(capacity: usize, budget: usize) -> Self {
        Self {
            budget,
            ..Self::new(capacity)
        }
    }

    /// Like [`new`](Self::new) with a smaller byte budget, to test the byte bound with small payloads.
    #[cfg(test)]
    fn with_byte_budget(capacity: usize, max_bytes: usize) -> Self {
        Self {
            max_bytes,
            ..Self::new(capacity)
        }
    }

    /// Applies one message. `relative_topic` is the topic without the leading `<TwinName>/`.
    ///
    /// 1. The topic is split at `/`; every level is a node, missing ancestors become groups. An empty topic is
    ///    [`Applied::Ignored`]; empty levels, more than [`MAX_LEVELS`] levels, more than [`MAX_TOPIC_BYTES`] bytes
    ///    and more than [`MAX_NODES`] nodes are invalid, and so is a level with `+`, `#` or NUL (the server
    ///    rejects those too).
    /// 2. The topic `registerFunction` is a control topic: no node, [`Applied::Registration`].
    /// 3. A payload rejected by [`payload::classify`] is counted and remembered; no node is created.
    /// 4. A value payload belongs to the node at the topic, except `X/return`, which belongs to the variable `X`
    ///    (and no `return` node exists). A node that receives a value becomes a variable.
    /// 5. A function payload makes the node at the topic a function; its samples carry the parameters.
    /// 6. A function payload on a variable or a value on a function is invalid and changes nothing.
    /// 7. The first value fixes the type. Integer followed by Real widens the variable to Real silently (and from
    ///    then on integer numbers are stored as Real); any other change stores the sample with its own type,
    ///    switches the variable to the new type and sets a warning.
    /// 8. Limits: see the module documentation. A function payload with more than [`MAX_PARAMETERS`] parameters
    ///    or a parameter name longer than [`MAX_PARAMETER_NAME_BYTES`] bytes is valid for the server but is
    ///    counted as an invalid message by this client; texts are cut.
    ///
    /// Edge of rule 4: the result topic `X/return/return` belongs to a variable `X/return`, which can never
    /// receive values of its own through `X/return` (that topic goes to `X`). A real attribute named `return`
    /// below a variable cannot be told apart from a result and is therefore stored in its parent.
    pub fn apply(&mut self, relative_topic: &str, payload: &[u8]) -> Applied {
        if relative_topic.is_empty() {
            return Applied::Ignored;
        }
        if relative_topic == REGISTER_FUNCTION {
            return Applied::Registration {
                empty: payload::is_empty_registration_request(payload),
            };
        }
        if let Err(reason) = check_topic(relative_topic) {
            return self.reject(relative_topic, &reason);
        }
        let parsed = match payload::classify(payload) {
            Ok(p) => p,
            Err(e) => return self.reject(relative_topic, &e.to_string()),
        };
        match parsed {
            Payload::Value { time_ms, value } => {
                let path = match relative_topic.rsplit_once('/') {
                    Some((parent, RETURN_LEVEL)) => parent,
                    _ => relative_topic,
                };
                if let Err(reason) = self.prepare(path, NodeKind::Variable) {
                    return self.reject(relative_topic, &reason);
                }
                self.store_value(path, time_ms, bound_value(value));
                Applied::Value {
                    path: path.to_owned(),
                }
            }
            Payload::Function {
                time_ms,
                parameters,
            } => {
                let path = relative_topic;
                if parameters.len() > MAX_PARAMETERS {
                    let reason =
                        format!("a function call has more than {MAX_PARAMETERS} parameters");
                    return self.reject(relative_topic, &reason);
                }
                if parameters
                    .iter()
                    .any(|p| p.name.len() > MAX_PARAMETER_NAME_BYTES)
                {
                    let reason =
                        format!("a parameter name is longer than {MAX_PARAMETER_NAME_BYTES} bytes");
                    return self.reject(relative_topic, &reason);
                }
                if let Err(reason) = self.prepare(path, NodeKind::Function) {
                    return self.reject(relative_topic, &reason);
                }
                let parameters = bound_parameters(parameters);
                self.push_sample(path, time_ms, Content::Parameters(parameters));
                Applied::Function {
                    path: path.to_owned(),
                }
            }
        }
    }

    /// All nodes, parents before children.
    pub fn nodes(&self) -> Vec<NodeInfo> {
        self.nodes.iter().map(Node::info).collect()
    }

    /// The nodes that are new or changed since the previous call (or since the model was created), parents before
    /// children. Clears the change marks.
    pub fn take_changed(&mut self) -> Vec<NodeInfo> {
        if !self.any_dirty {
            return Vec::new();
        }
        self.any_dirty = false;
        self.nodes
            .iter_mut()
            .filter(|n| n.dirty)
            .map(|n| {
                n.dirty = false;
                n.info()
            })
            .collect()
    }

    /// True if [`take_changed`](Self::take_changed) would return something.
    pub fn has_changes(&self) -> bool {
        self.any_dirty
    }

    /// The first `limit` samples of the node with `seq > after_seq`, oldest first. `None` for an unknown node.
    /// `oldest_seq` and `newest_seq` describe the range the node currently retains (not the returned page; both 0
    /// if there are no samples). If `after_seq` is below that range the page starts at the oldest retained
    /// sample; it is empty if `after_seq >= newest_seq`.
    pub fn samples(&self, path: &str, after_seq: u64, limit: usize) -> Option<SamplePage> {
        let node = &self.nodes[*self.index.get(path)?];
        let (oldest_seq, newest_seq) = match (node.samples.front(), node.samples.back()) {
            (Some(first), Some(last)) => (first.seq, last.seq),
            _ => (0, 0),
        };
        // seq values are contiguous, so the position follows from the number
        let len = node.samples.len();
        let start = if after_seq < oldest_seq {
            0
        } else {
            usize::try_from(after_seq - oldest_seq).map_or(usize::MAX, |d| d.saturating_add(1))
        };
        let start = start.min(len);
        let end = start.saturating_add(limit).min(len);
        let samples = node.samples.range(start..end).map(Sample::dto).collect();
        Some(SamplePage {
            samples,
            oldest_seq,
            newest_seq,
        })
    }

    /// Number of messages rejected so far.
    pub fn invalid_messages(&self) -> u64 {
        self.invalid
    }

    /// Text of the most recent rejection, including the topic (at most [`MAX_INVALID_TEXT_CHARS`] characters).
    pub fn last_invalid(&self) -> Option<&str> {
        self.last_invalid.as_deref()
    }

    // ------------------------------------------------------------------------------------------------------

    fn reject(&mut self, topic: &str, reason: &str) -> Applied {
        self.invalid += 1;
        let text: String = format!("{topic}: {reason}")
            .chars()
            .map(|c| if c.is_control() { '?' } else { c })
            .collect();
        self.last_invalid = Some(if text.chars().count() > MAX_INVALID_TEXT_CHARS {
            let mut cut: String = text.chars().take(MAX_INVALID_TEXT_CHARS - 1).collect();
            cut.push('…');
            cut
        } else {
            text
        });
        Applied::Invalid
    }

    /// Makes sure the node at `path` exists with the wanted kind (creating missing ancestors as groups) or
    /// returns the reason why it cannot. Nothing is changed in the error case.
    fn prepare(&mut self, path: &str, kind: NodeKind) -> Result<(), String> {
        if let Some(&i) = self.index.get(path) {
            let node = &mut self.nodes[i];
            return match (node.kind, kind) {
                (NodeKind::Variable, NodeKind::Function) => {
                    Err("a function call arrived for a variable".to_owned())
                }
                (NodeKind::Function, NodeKind::Variable) => {
                    Err("a value arrived for a function".to_owned())
                }
                (current, wanted) if current == wanted => Ok(()),
                (_, wanted) => {
                    // a group becomes a variable or a function
                    node.kind = wanted;
                    node.dirty = true;
                    self.any_dirty = true;
                    Ok(())
                }
            };
        }
        // count the missing levels first, so that nothing is created when the limit is hit
        let mut missing = 1;
        let mut end = path.len();
        while let Some(slash) = path[..end].rfind('/') {
            end = slash;
            if self.index.contains_key(&path[..end]) {
                break;
            }
            missing += 1;
        }
        if self.nodes.len() + missing > MAX_NODES {
            return Err(format!("the twin has too many nodes (limit {MAX_NODES})"));
        }
        let mut parent: Option<&str> = None;
        let mut pos = 0;
        loop {
            let next = path[pos..].find('/').map(|i| pos + i);
            let current = &path[..next.unwrap_or(path.len())];
            if !self.index.contains_key(current) {
                let name = current.rsplit('/').next().unwrap_or(current).to_owned();
                let node_kind = if next.is_none() {
                    kind
                } else {
                    NodeKind::Group
                };
                self.index.insert(current.to_owned(), self.nodes.len());
                self.nodes.push(Node {
                    path: current.to_owned(),
                    name,
                    parent: parent.map(str::to_owned),
                    kind: node_kind,
                    value_type: None,
                    warning: None,
                    samples: VecDeque::new(),
                    total: 0,
                    dirty: true,
                });
                self.any_dirty = true;
            }
            parent = Some(current);
            match next {
                Some(i) => pos = i + 1,
                None => return Ok(()),
            }
        }
    }

    /// Stores a value sample at an existing variable node and applies the type rules.
    fn store_value(&mut self, path: &str, time_ms: i64, mut value: Value) {
        let Some(&i) = self.index.get(path) else {
            return;
        };
        let new_type = value.value_type();
        let node = &mut self.nodes[i];
        match node.value_type {
            None => node.value_type = Some(new_type),
            Some(old) if old == new_type => {}
            Some(ValueType::Integer) if new_type == ValueType::Real => {
                node.value_type = Some(ValueType::Real)
            }
            Some(ValueType::Real) if new_type == ValueType::Integer => {
                // the variable is Real: integer numbers are stored as Real
                value = match value {
                    Value::Integer(n) => Value::Real(n as f64),
                    Value::BigInteger { approx, .. } => Value::Real(approx),
                    other => other,
                };
            }
            Some(old) => {
                node.warning = Some(format!(
                    "The type of the values changed from {} to {}.",
                    type_name(old),
                    type_name(new_type)
                ));
                node.value_type = Some(new_type);
            }
        }
        self.push_sample(path, time_ms, Content::Value(value));
    }

    /// The number of samples a node may retain now.
    fn effective_capacity(&self) -> usize {
        let share = self.budget / self.nodes.len().max(1);
        self.capacity.min(share.max(MIN_SAMPLES_PER_NODE))
    }

    fn push_sample(&mut self, path: &str, time_ms: i64, content: Content) {
        let Some(&i) = self.index.get(path) else {
            return;
        };
        let limit = self.effective_capacity();
        let cost = std::mem::size_of::<Sample>() + heap_bytes(&content);
        let node = &mut self.nodes[i];
        let len_before = node.samples.len();
        node.total += 1;
        // `>=` and a loop: the capacity may have shrunk since the last write to this node
        while node.samples.len() >= limit {
            if let Some(old) = node.samples.pop_front() {
                self.retained -= 1;
                self.retained_bytes -= old.cost;
            }
        }
        node.samples.push_back(Sample {
            seq: node.total,
            time_ms,
            content,
            cost,
        });
        self.retained += 1;
        self.retained_bytes += cost;
        self.multi_nodes -= usize::from(len_before > 1);
        self.multi_nodes += usize::from(node.samples.len() > 1);
        node.dirty = true;
        self.any_dirty = true;
        if self.retained > self.budget + self.budget / 10 {
            self.trim_all(limit);
        }
        if self.retained_bytes > self.max_bytes {
            self.trim_bytes(i);
        }
    }

    /// Removes the `count` oldest samples of a node and keeps the totals right. The ring buffer is shrunk if
    /// `force_shrink` is set (passes over all nodes) or if it holds more than twice the capacity it needs;
    /// shrinking on every trim would copy the whole ring for every message once a twin sits at its budget.
    fn drop_oldest(&mut self, node: usize, count: usize, force_shrink: bool) {
        let node = &mut self.nodes[node];
        let before = node.samples.len();
        for old in node.samples.drain(..count) {
            self.retained -= 1;
            self.retained_bytes -= old.cost;
        }
        let after = node.samples.len();
        self.multi_nodes -= usize::from(before > 1);
        self.multi_nodes += usize::from(after > 1);
        if force_shrink || node.samples.capacity() > 2 * after.max(8) {
            node.samples.shrink_to_fit();
        }
    }

    /// Trims every node to `limit` samples and gives the memory back.
    fn trim_all(&mut self, limit: usize) {
        for i in 0..self.nodes.len() {
            let len = self.nodes[i].samples.len();
            if len > limit {
                self.drop_oldest(i, len - limit, true);
            }
        }
    }

    /// Brings the retained bytes within the budget: first the node just written drops its oldest samples (it
    /// keeps its newest), then, if needed, passes over all nodes drop the oldest half of every node.
    fn trim_bytes(&mut self, written: usize) {
        while self.retained_bytes > self.max_bytes && self.nodes[written].samples.len() > 1 {
            let node = &self.nodes[written];
            // drop enough from the front, but never the newest
            let mut excess = self.retained_bytes - self.max_bytes;
            let mut count = 0;
            for sample in node.samples.iter().take(node.samples.len() - 1) {
                count += 1;
                if sample.cost >= excess {
                    break;
                }
                excess -= sample.cost;
            }
            self.drop_oldest(written, count, false);
        }
        // a pass can only help while some node holds more than one sample; once every node is down to its
        // newest sample (nodes x one sample exceed the budget) writes do not walk all nodes any more
        while self.retained_bytes > self.max_bytes && self.multi_nodes > 0 {
            self.full_passes += 1;
            for i in 0..self.nodes.len() {
                let len = self.nodes[i].samples.len();
                if len > 1 {
                    self.drop_oldest(i, len / 2, true);
                }
            }
        }
    }
}

fn type_name(t: ValueType) -> &'static str {
    match t {
        ValueType::Real => "Real",
        ValueType::Integer => "Integer",
        ValueType::Boolean => "Boolean",
        ValueType::Rational => "Rational",
        ValueType::Complex => "Complex",
        ValueType::String => "String",
    }
}

/// Non-empty levels, at most [`MAX_LEVELS`] levels and [`MAX_TOPIC_BYTES`] bytes.
fn check_topic(topic: &str) -> Result<(), String> {
    if topic.len() > MAX_TOPIC_BYTES {
        return Err(format!("the topic is longer than {MAX_TOPIC_BYTES} bytes"));
    }
    let mut levels = 0;
    for level in topic.split('/') {
        if level.is_empty() {
            return Err("the topic has an empty level".to_owned());
        }
        if level.contains(['+', '#', '\0']) {
            return Err("the topic contains a wildcard (+ or #) or a NUL character".to_owned());
        }
        levels += 1;
    }
    if levels > MAX_LEVELS {
        return Err(format!("the topic has more than {MAX_LEVELS} levels"));
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    const TP: &str = "2026-11-17T09:40:12.345Z";

    fn val(json_value: &str) -> Vec<u8> {
        format!(r#"{{"time_point":"{TP}","value":{json_value}}}"#).into_bytes()
    }

    fn func(params: &str) -> Vec<u8> {
        format!(r#"{{"time_point":"{TP}","parameters":{params}}}"#).into_bytes()
    }

    fn model() -> TwinModel {
        TwinModel::new(100)
    }

    fn node<'a>(nodes: &'a [NodeInfo], path: &str) -> &'a NodeInfo {
        nodes
            .iter()
            .find(|n| n.path == path)
            .unwrap_or_else(|| panic!("no node {path}"))
    }

    fn paths(nodes: &[NodeInfo]) -> Vec<&str> {
        nodes.iter().map(|n| n.path.as_str()).collect()
    }

    #[test]
    fn builds_groups_and_variable_from_a_topic() {
        let mut m = model();
        assert_eq!(
            m.apply("Pump/Motor/speed", &val("1500")),
            Applied::Value {
                path: "Pump/Motor/speed".into()
            }
        );
        let nodes = m.nodes();
        assert_eq!(paths(&nodes), ["Pump", "Pump/Motor", "Pump/Motor/speed"]);
        assert_eq!(nodes[0].kind, NodeKind::Group);
        assert_eq!(nodes[0].parent, None);
        assert_eq!(nodes[0].value_type, None);
        assert_eq!(nodes[1].parent.as_deref(), Some("Pump"));
        let v = &nodes[2];
        assert_eq!(
            (v.kind, v.value_type, v.sample_count),
            (NodeKind::Variable, Some(ValueType::Integer), 1)
        );
        assert_eq!(v.name, "speed");
        assert_eq!(v.parent.as_deref(), Some("Pump/Motor"));
        let latest = v.latest.as_ref().unwrap();
        assert_eq!(
            (latest.seq, latest.time_ms),
            (1, payload::parse_time_point(TP).unwrap())
        );
        assert_eq!(latest.value.as_ref().unwrap().text, "1500");
        assert!(latest.parameters.is_none());
        assert!(v.warning.is_none());
    }

    #[test]
    fn single_level_variable_and_siblings() {
        let mut m = model();
        m.apply("a", &val("1"));
        m.apply("g/b", &val("2"));
        m.apply("g/c", &val("3"));
        assert_eq!(paths(&m.nodes()), ["a", "g", "g/b", "g/c"]);
    }

    #[test]
    fn empty_topic_is_ignored_and_empty_levels_are_invalid() {
        let mut m = model();
        assert_eq!(m.apply("", &val("1")), Applied::Ignored);
        assert_eq!(m.invalid_messages(), 0);
        for t in ["/", "a//b", "/a", "a/"] {
            assert_eq!(m.apply(t, &val("1")), Applied::Invalid, "{t}");
        }
        assert_eq!(m.invalid_messages(), 4);
        assert!(m.nodes().is_empty());
        assert!(m.last_invalid().unwrap().contains("empty level"));
    }

    #[test]
    fn register_function_is_a_control_topic() {
        let mut m = model();
        let empty = br#"{"linked_variable_return":"","linked_variables":[],"qualified_name":""}"#;
        assert_eq!(
            m.apply("registerFunction", empty),
            Applied::Registration { empty: true }
        );
        let real = br#"{"linked_variable_return":"T::r","linked_variables":[["a","T::a"]],"qualified_name":"T::f"}"#;
        assert_eq!(
            m.apply("registerFunction", real),
            Applied::Registration { empty: false }
        );
        assert_eq!(
            m.apply("registerFunction", b"garbage"),
            Applied::Registration { empty: false }
        );
        assert!(m.nodes().is_empty());
        assert!(!m.has_changes());
        assert_eq!(m.invalid_messages(), 0);
        // only the single-level topic is special
        assert_eq!(
            m.apply("x/registerFunction", &val("1")),
            Applied::Value {
                path: "x/registerFunction".into()
            }
        );
    }

    #[test]
    fn invalid_payload_creates_no_node() {
        let mut m = model();
        assert_eq!(m.apply("a/b", b"not json"), Applied::Invalid);
        assert_eq!(m.apply("a/c", br#"{"value":1}"#), Applied::Invalid);
        assert_eq!(m.apply("a/d", &val("\"1/0\"")), Applied::Invalid);
        assert_eq!(m.invalid_messages(), 3);
        assert!(m.nodes().is_empty());
        let last = m.last_invalid().unwrap();
        assert!(last.starts_with("a/d: "), "{last}");
    }

    #[test]
    fn last_invalid_is_bounded_and_single_line() {
        let mut m = model();
        let topic = format!("{}{}", "t".repeat(MAX_TOPIC_BYTES - 1), "\n");
        // too long a topic is rejected by the topic rule, the message stays bounded
        assert_eq!(m.apply(&format!("{topic}x"), &val("1")), Applied::Invalid);
        let text = m.last_invalid().unwrap();
        assert!(text.chars().count() <= MAX_INVALID_TEXT_CHARS);
        assert!(!text.contains('\n'));
    }

    #[test]
    fn topic_limits() {
        let mut m = model();
        let ok16 = vec!["a"; MAX_LEVELS].join("/");
        assert!(matches!(m.apply(&ok16, &val("1")), Applied::Value { .. }));
        let too_deep = vec!["a"; MAX_LEVELS + 1].join("/");
        assert_eq!(m.apply(&too_deep, &val("1")), Applied::Invalid);
        let ok512 = "x".repeat(MAX_TOPIC_BYTES);
        assert!(matches!(m.apply(&ok512, &val("1")), Applied::Value { .. }));
        let too_long = "x".repeat(MAX_TOPIC_BYTES + 1);
        assert_eq!(m.apply(&too_long, &val("1")), Applied::Invalid);
        assert_eq!(m.invalid_messages(), 2);
    }

    #[test]
    fn node_limit() {
        let mut m = model();
        for i in 0..MAX_NODES {
            assert!(matches!(
                m.apply(&format!("n{i}"), &val("1")),
                Applied::Value { .. }
            ));
        }
        assert_eq!(m.apply("one_more", &val("1")), Applied::Invalid);
        // a new path with missing ancestors creates nothing
        assert_eq!(m.apply("g/h", &val("1")), Applied::Invalid);
        assert_eq!(m.nodes().len(), MAX_NODES);
        // existing nodes still work
        assert!(matches!(m.apply("n0", &val("2")), Applied::Value { .. }));
        assert_eq!(m.invalid_messages(), 2);
    }

    #[test]
    fn return_belongs_to_the_parent_variable() {
        let mut m = model();
        assert_eq!(
            m.apply("T/X/return", &val("5")),
            Applied::Value { path: "T/X".into() }
        );
        let nodes = m.nodes();
        assert_eq!(paths(&nodes), ["T", "T/X"]);
        assert_eq!(node(&nodes, "T/X").kind, NodeKind::Variable);
        assert_eq!(node(&nodes, "T/X").sample_count, 1);
        // then X itself: the same variable, seq continues
        m.apply("T/X", &val("6"));
        let nodes = m.nodes();
        assert_eq!(node(&nodes, "T/X").sample_count, 2);
        assert_eq!(node(&nodes, "T/X").latest.as_ref().unwrap().seq, 2);
        m.apply("T/X/return", &val("7"));
        assert_eq!(m.nodes().len(), 2);
        assert_eq!(m.samples("T/X", 0, 10).unwrap().samples.len(), 3);
        assert!(m.samples("T/X/return", 0, 10).is_none());
    }

    #[test]
    fn return_after_x_and_single_level_return() {
        let mut m = model();
        m.apply("X", &val("1"));
        m.apply("X/return", &val("2"));
        assert_eq!(paths(&m.nodes()), ["X"]);
        assert_eq!(m.nodes()[0].sample_count, 2);
        // a root named "return" is a normal variable
        assert_eq!(
            m.apply("return", &val("1")),
            Applied::Value {
                path: "return".into()
            }
        );
        assert_eq!(paths(&m.nodes()), ["X", "return"]);
        // the parent of a result becomes a variable even when it was a group
        m.apply("G/child", &val("1"));
        m.apply("G/return", &val("9"));
        let nodes = m.nodes();
        assert_eq!(node(&nodes, "G").kind, NodeKind::Variable);
        assert_eq!(node(&nodes, "G/child").kind, NodeKind::Variable);
    }

    #[test]
    fn group_becomes_variable_and_keeps_children() {
        let mut m = model();
        m.apply("a/b/c", &val("1"));
        m.take_changed();
        assert_eq!(m.nodes()[1].kind, NodeKind::Group);
        m.apply("a/b", &val("true"));
        let changed = m.take_changed();
        assert_eq!(paths(&changed), ["a/b"]);
        assert_eq!(changed[0].kind, NodeKind::Variable);
        assert_eq!(changed[0].value_type, Some(ValueType::Boolean));
        assert_eq!(m.nodes().len(), 3);
        assert_eq!(node(&m.nodes(), "a/b/c").parent.as_deref(), Some("a/b"));
    }

    #[test]
    fn function_payload_creates_function_node() {
        let mut m = model();
        let p = func(r#"[{"name":"p","value":2.5},{"name":"on","value":true}]"#);
        assert_eq!(
            m.apply("T/V/calc", &p),
            Applied::Function {
                path: "T/V/calc".into()
            }
        );
        let nodes = m.nodes();
        assert_eq!(paths(&nodes), ["T", "T/V", "T/V/calc"]);
        let f = node(&nodes, "T/V/calc");
        assert_eq!(f.kind, NodeKind::Function);
        assert_eq!(f.value_type, None);
        assert_eq!(f.sample_count, 1);
        let s = f.latest.as_ref().unwrap();
        assert!(s.value.is_none());
        let params = s.parameters.as_ref().unwrap();
        assert_eq!(params.len(), 2);
        assert_eq!(params[0].name, "p");
        assert_eq!(params[0].value.text, "2.5");
        assert_eq!(params[1].value.value_type, ValueType::Boolean);
        // a second call, also with no parameters
        m.apply("T/V/calc", &func("[]"));
        assert_eq!(node(&m.nodes(), "T/V/calc").sample_count, 2);
        // a node below a function node is allowed; the function stays a function
        assert!(matches!(
            m.apply("T/V/calc/x", &val("1")),
            Applied::Value { .. }
        ));
        assert_eq!(node(&m.nodes(), "T/V/calc").kind, NodeKind::Function);
        assert_eq!(node(&m.nodes(), "T/V").kind, NodeKind::Group);
    }

    #[test]
    fn kind_conflicts_are_invalid_and_change_nothing() {
        let mut m = model();
        m.apply("v", &val("1"));
        let before = m.nodes();
        assert_eq!(m.apply("v", &func("[]")), Applied::Invalid);
        assert_eq!(m.nodes(), before);
        m.apply("f", &func("[]"));
        assert_eq!(m.apply("f", &val("1")), Applied::Invalid);
        // the result topic of a function node is a value on a function
        assert_eq!(m.apply("f/return", &val("1")), Applied::Invalid);
        assert_eq!(node(&m.nodes(), "f").kind, NodeKind::Function);
        assert_eq!(node(&m.nodes(), "f").sample_count, 1);
        assert_eq!(m.invalid_messages(), 3);
        assert!(m.last_invalid().unwrap().starts_with("f/return: "));
        // a group may become a function
        m.apply("g/h", &val("1"));
        assert!(matches!(
            m.apply("g", &func("[]")),
            Applied::Function { .. }
        ));
        assert_eq!(node(&m.nodes(), "g").kind, NodeKind::Function);
    }

    #[test]
    fn integer_then_real_widens_silently() {
        let mut m = model();
        m.apply("x", &val("1"));
        m.apply("x", &val("2.5"));
        let n = m.nodes();
        let x = node(&n, "x");
        assert_eq!(x.value_type, Some(ValueType::Real));
        assert!(x.warning.is_none());
        // later integer numbers are stored as Real
        m.apply("x", &val("3"));
        m.apply("x", &val("18446744073709551615"));
        let page = m.samples("x", 0, 10).unwrap();
        let types: Vec<ValueType> = page
            .samples
            .iter()
            .map(|s| s.value.as_ref().unwrap().value_type)
            .collect();
        assert_eq!(
            types,
            [
                ValueType::Integer,
                ValueType::Real,
                ValueType::Real,
                ValueType::Real
            ]
        );
        assert_eq!(page.samples[2].value.as_ref().unwrap().text, "3.0");
        assert_eq!(page.samples[2].value.as_ref().unwrap().number, Some(3.0));
        assert!(page.samples[3].value.as_ref().unwrap().number.is_some());
        assert!(node(&m.nodes(), "x").warning.is_none());
    }

    #[test]
    fn real_first_then_integer_stays_real() {
        let mut m = model();
        m.apply("x", &val("1.5"));
        m.apply("x", &val("2"));
        let n = m.nodes();
        assert_eq!(node(&n, "x").value_type, Some(ValueType::Real));
        assert!(node(&n, "x").warning.is_none());
        assert_eq!(
            node(&n, "x")
                .latest
                .as_ref()
                .unwrap()
                .value
                .as_ref()
                .unwrap()
                .text,
            "2.0"
        );
    }

    #[test]
    fn other_type_changes_warn_and_store_the_sample_with_its_own_type() {
        let mut m = model();
        m.apply("x", &val("1"));
        m.apply("x", &val("\"hello\""));
        let n = m.nodes();
        let x = node(&n, "x");
        assert_eq!(x.value_type, Some(ValueType::String));
        let w = x.warning.as_deref().unwrap();
        assert!(w.contains("Integer") && w.contains("String"), "{w}");
        assert_eq!(
            x.latest
                .as_ref()
                .unwrap()
                .value
                .as_ref()
                .unwrap()
                .value_type,
            ValueType::String
        );
        assert_eq!(x.sample_count, 2);
        // the warning stays when the next samples agree with the new type
        m.apply("x", &val("\"again\""));
        assert!(node(&m.nodes(), "x").warning.is_some());
        // and is updated by the next change
        m.apply("x", &val("true"));
        let n = m.nodes();
        let w = node(&n, "x").warning.as_deref().unwrap();
        assert!(w.contains("String") && w.contains("Boolean"), "{w}");
        // Real to Integer is a widening only in the other direction: here Real stays Real, Boolean to Real warns
        m.apply("x", &val("2.5"));
        assert!(node(&m.nodes(), "x")
            .warning
            .as_deref()
            .unwrap()
            .contains("Real"));
    }

    #[test]
    fn complex_rational_and_big_integer_types() {
        let mut m = model();
        m.apply("r", &val("\"3/4\""));
        m.apply(
            "z",
            format!(r#"{{"time_point":"{TP}","real_value":1.5,"imaginary_value":-2.0}}"#)
                .as_bytes(),
        );
        m.apply("big", &val("18446744073709551615"));
        let n = m.nodes();
        assert_eq!(node(&n, "r").value_type, Some(ValueType::Rational));
        assert_eq!(node(&n, "z").value_type, Some(ValueType::Complex));
        assert_eq!(
            node(&n, "z")
                .latest
                .as_ref()
                .unwrap()
                .value
                .as_ref()
                .unwrap()
                .text,
            "1.5 - 2.0i"
        );
        assert_eq!(node(&n, "big").value_type, Some(ValueType::Integer));
        // BigInteger and Integer are the same type: no warning
        m.apply("big", &val("5"));
        assert!(node(&m.nodes(), "big").warning.is_none());
    }

    #[test]
    fn seq_and_sample_count_survive_ring_wrap_around() {
        let mut m = TwinModel::new(5);
        for i in 1..=12 {
            m.apply("v", &val(&i.to_string()));
        }
        let n = m.nodes();
        assert_eq!(node(&n, "v").sample_count, 12);
        assert_eq!(node(&n, "v").latest.as_ref().unwrap().seq, 12);
        let page = m.samples("v", 0, 100).unwrap();
        assert_eq!((page.oldest_seq, page.newest_seq), (8, 12));
        let seqs: Vec<u64> = page.samples.iter().map(|s| s.seq).collect();
        assert_eq!(seqs, [8, 9, 10, 11, 12]);
        assert_eq!(page.samples[0].value.as_ref().unwrap().text, "8");
    }

    #[test]
    fn samples_paging() {
        let mut m = TwinModel::new(5);
        for i in 1..=12 {
            m.apply("v", &val(&i.to_string()));
        }
        let seqs = |after, limit| -> Vec<u64> {
            m.samples("v", after, limit)
                .unwrap()
                .samples
                .iter()
                .map(|s| s.seq)
                .collect()
        };
        assert_eq!(seqs(0, 2), [8, 9]);
        assert_eq!(seqs(9, 2), [10, 11]);
        assert_eq!(seqs(11, 2), [12]);
        assert_eq!(seqs(12, 2), Vec::<u64>::new());
        assert_eq!(seqs(100, 2), Vec::<u64>::new());
        assert_eq!(seqs(7, 0), Vec::<u64>::new());
        assert_eq!(seqs(8, usize::MAX), [9, 10, 11, 12]);
        // after_seq inside the dropped range starts at the oldest
        assert_eq!(seqs(3, 10), [8, 9, 10, 11, 12]);
        // walk through everything page by page
        let mut after = 0;
        let mut all = Vec::new();
        loop {
            let page = m.samples("v", after, 2).unwrap();
            if page.samples.is_empty() {
                break;
            }
            after = page.samples.last().unwrap().seq;
            all.extend(page.samples.iter().map(|s| s.seq));
        }
        assert_eq!(all, [8, 9, 10, 11, 12]);
    }

    #[test]
    fn page_bounds_describe_the_retained_range_not_the_page() {
        let mut m = TwinModel::new(5);
        for i in 1..=12 {
            m.apply("v", &val(&i.to_string()));
        }
        // a small page in the middle: the bounds are still those of the ring buffer
        let page = m.samples("v", 9, 2).unwrap();
        assert_eq!(
            page.samples.iter().map(|s| s.seq).collect::<Vec<_>>(),
            [10, 11]
        );
        assert_eq!((page.oldest_seq, page.newest_seq), (8, 12));
        // after_seq at or beyond the newest: empty page, same bounds
        for after in [12, 13, u64::MAX] {
            let page = m.samples("v", after, 10).unwrap();
            assert!(page.samples.is_empty());
            assert_eq!((page.oldest_seq, page.newest_seq), (8, 12));
        }
        // after_seq below the retained range starts at the oldest retained sample
        let page = m.samples("v", 0, 1).unwrap();
        assert_eq!(page.samples[0].seq, 8);
        assert_eq!((page.oldest_seq, page.newest_seq), (8, 12));
    }

    #[test]
    fn samples_of_unknown_and_empty_nodes() {
        let mut m = model();
        assert!(m.samples("nope", 0, 10).is_none());
        m.apply("g/v", &val("1"));
        let page = m.samples("g", 0, 10).unwrap();
        assert!(page.samples.is_empty());
        assert_eq!((page.oldest_seq, page.newest_seq), (0, 0));
    }

    #[test]
    fn capacity_zero_is_treated_as_one() {
        let mut m = TwinModel::new(0);
        m.apply("v", &val("1"));
        m.apply("v", &val("2"));
        let page = m.samples("v", 0, 10).unwrap();
        assert_eq!(page.samples.len(), 1);
        assert_eq!(page.samples[0].seq, 2);
    }

    #[test]
    fn function_samples_also_wrap() {
        let mut m = TwinModel::new(2);
        for _ in 0..3 {
            m.apply("f", &func("[]"));
        }
        let page = m.samples("f", 0, 10).unwrap();
        assert_eq!((page.oldest_seq, page.newest_seq), (2, 3));
        assert!(page.samples.iter().all(|s| s.parameters.is_some()));
    }

    #[test]
    fn take_changed_semantics() {
        let mut m = model();
        assert!(!m.has_changes());
        assert!(m.take_changed().is_empty());

        m.apply("a/b", &val("1"));
        m.apply("a/c", &val("2"));
        assert!(m.has_changes());
        let first = m.take_changed();
        // new nodes, parents first
        assert_eq!(paths(&first), ["a", "a/b", "a/c"]);
        assert!(!m.has_changes());
        assert!(m.take_changed().is_empty());

        // only the node that changed
        m.apply("a/b", &val("3"));
        let second = m.take_changed();
        assert_eq!(paths(&second), ["a/b"]);
        assert_eq!(second[0].sample_count, 2);

        // several samples between two calls: one entry with the latest
        m.apply("a/c", &val("4"));
        m.apply("a/c", &val("5"));
        let third = m.take_changed();
        assert_eq!(paths(&third), ["a/c"]);
        assert_eq!(third[0].latest.as_ref().unwrap().seq, 3);
        assert_eq!(
            third[0]
                .latest
                .as_ref()
                .unwrap()
                .value
                .as_ref()
                .unwrap()
                .text,
            "5"
        );

        // rejected messages and control topics are no change
        m.apply("a/b", b"junk");
        m.apply("registerFunction", b"{}");
        m.apply("a/b", &func("[]"));
        assert!(!m.has_changes());
        assert!(m.take_changed().is_empty());

        // nodes() is not affected by take_changed and lists everything
        assert_eq!(paths(&m.nodes()), ["a", "a/b", "a/c"]);
    }

    #[test]
    fn take_changed_reports_a_warning_and_new_late_nodes() {
        let mut m = model();
        m.apply("v", &val("1"));
        m.take_changed();
        m.apply("v", &val("\"s\""));
        let changed = m.take_changed();
        assert!(changed[0].warning.is_some());
        // a node that appears at run time (e.g. after a function registration)
        m.apply("v/newFn", &func("[]"));
        assert_eq!(paths(&m.take_changed()), ["v/newFn"]);
    }

    #[test]
    fn samples_with_a_huge_after_seq_never_overflow() {
        let mut m = model();
        m.apply("g/leaf", &val("1"));
        // a node without samples: oldest_seq is 0 and after_seq - 0 + 1 would overflow
        for after in [u64::MAX, u64::MAX - 1, 0] {
            let page = m.samples("g", after, 5).unwrap();
            assert!(page.samples.is_empty());
            assert_eq!((page.oldest_seq, page.newest_seq), (0, 0));
        }
        assert!(m
            .samples("g/leaf", u64::MAX, usize::MAX)
            .unwrap()
            .samples
            .is_empty());
        assert_eq!(m.samples("g/leaf", 0, usize::MAX).unwrap().samples.len(), 1);
    }

    #[test]
    fn wildcards_and_nul_in_a_level_are_invalid() {
        let mut m = model();
        for t in ["a/b+c", "a/#", "+", "a\u{0}b/c", "x/y#"] {
            assert_eq!(m.apply(t, &val("1")), Applied::Invalid, "{t:?}");
        }
        assert!(m.nodes().is_empty());
        assert_eq!(m.invalid_messages(), 5);
    }

    #[test]
    fn return_of_return_edge() {
        let mut m = model();
        assert_eq!(
            m.apply("X/return/return", &val("1")),
            Applied::Value {
                path: "X/return".into()
            }
        );
        // X/return goes to X, so the node X/return never receives its own values through that topic
        assert_eq!(
            m.apply("X/return", &val("2")),
            Applied::Value { path: "X".into() }
        );
        let n = m.nodes();
        assert_eq!(node(&n, "X/return").sample_count, 1);
        assert_eq!(node(&n, "X").sample_count, 1);
    }

    #[test]
    fn long_texts_are_cut_at_a_character_boundary() {
        let mut m = model();
        let long = "ä".repeat(MAX_TEXT_BYTES); // 2 bytes per character
        m.apply("t", &val(&format!("\"{long}\"")));
        let page = m.samples("t", 0, 1).unwrap();
        let text = page.samples[0].value.as_ref().unwrap().text.clone();
        assert!(
            text.len() <= MAX_TEXT_BYTES && text.ends_with('…'),
            "{}",
            text.len()
        );
        assert!(text.starts_with("äää"));
        // exactly at the limit stays unchanged
        let exact = "a".repeat(MAX_TEXT_BYTES);
        m.apply("u", &val(&format!("\"{exact}\"")));
        let page = m.samples("u", 0, 1).unwrap();
        assert_eq!(page.samples[0].value.as_ref().unwrap().text, exact);
        // texts in parameters too
        let call = func(&format!(
            r#"[{{"name":"p","value":"{}"}}]"#,
            "x".repeat(10_000)
        ));
        m.apply("f", &call);
        let page = m.samples("f", 0, 1).unwrap();
        let p = &page.samples[0].parameters.as_ref().unwrap()[0];
        assert!(p.value.text.len() <= MAX_TEXT_BYTES && p.value.text.ends_with('…'));
    }

    #[test]
    fn parameter_limits() {
        let mut m = model();
        let params = |n: usize| {
            let items: Vec<String> = (0..n)
                .map(|i| format!(r#"{{"name":"p{i}","value":{i}}}"#))
                .collect();
            func(&format!("[{}]", items.join(",")))
        };
        assert!(matches!(
            m.apply("f", &params(MAX_PARAMETERS)),
            Applied::Function { .. }
        ));
        assert_eq!(m.apply("g", &params(MAX_PARAMETERS + 1)), Applied::Invalid);
        assert!(m.last_invalid().unwrap().contains("parameters"));
        let name = |n: usize| func(&format!(r#"[{{"name":"{}","value":1}}]"#, "n".repeat(n)));
        assert!(matches!(
            m.apply("h", &name(MAX_PARAMETER_NAME_BYTES)),
            Applied::Function { .. }
        ));
        assert_eq!(
            m.apply("i", &name(MAX_PARAMETER_NAME_BYTES + 1)),
            Applied::Invalid
        );
        // the rejected ones created no node
        assert_eq!(paths(&m.nodes()), ["f", "h"]);
    }

    #[test]
    fn per_twin_budget_shrinks_the_capacity_and_trims() {
        // budget 1000: with 5 nodes a node may keep 200 samples, with 10 nodes the floor of 100 applies
        let mut m = TwinModel::with_budget(1000, 1000);
        m.apply("n0", &val("0"));
        for i in 0..400 {
            m.apply("n0", &val(&i.to_string()));
        }
        // one node: the capacity is not reduced below... the budget share is 1000
        let page = m.samples("n0", 0, usize::MAX).unwrap();
        assert_eq!(page.samples.len(), 401);
        for i in 1..5 {
            m.apply(&format!("n{i}"), &val("1"));
        }
        // 5 nodes: 200 each. The node written next is trimmed lazily
        m.apply("n0", &val("x1"));
        assert_eq!(
            m.apply("n0", &val("1")),
            Applied::Value { path: "n0".into() }
        );
        let page = m.samples("n0", 0, usize::MAX).unwrap();
        assert!(page.samples.len() <= 200, "{}", page.samples.len());
        assert_eq!(page.newest_seq, node(&m.nodes(), "n0").sample_count);
        assert_eq!(
            page.newest_seq - page.oldest_seq + 1,
            page.samples.len() as u64
        );
        // more nodes: the floor of 100
        for i in 5..20 {
            m.apply(&format!("n{i}"), &val("1"));
        }
        for _ in 0..500 {
            m.apply("n1", &val("1"));
        }
        let kept = m.samples("n1", 0, usize::MAX).unwrap().samples.len();
        assert_eq!(kept, MIN_SAMPLES_PER_NODE);
    }

    #[test]
    fn retained_total_stays_near_the_budget_and_idle_nodes_are_trimmed() {
        let mut m = TwinModel::with_budget(1000, 1000);
        // two nodes fill up to 500 each (the capacity is 500 with two nodes)
        for _ in 0..600 {
            m.apply("a", &val("1"));
            m.apply("b", &val("1"));
        }
        assert_eq!(m.retained, 1000);
        // many more nodes appear; the old nodes are idle, but writes elsewhere trim everything
        for i in 0..8 {
            m.apply(&format!("c{i}"), &val("1"));
        }
        for _ in 0..300 {
            m.apply("c0", &val("1"));
        }
        // 10 nodes: capacity 100 each, nothing may stay above the budget by more than 10 %
        assert!(m.retained <= 1100, "{}", m.retained);
        let total: usize = m.nodes.iter().map(|n| n.samples.len()).sum();
        assert_eq!(total, m.retained);
        let page = m.samples("a", 0, usize::MAX).unwrap();
        assert!(page.samples.len() <= 500);
        assert_eq!(page.samples.last().unwrap().seq, page.newest_seq);
        assert_eq!(node(&m.nodes(), "a").sample_count, 600);
    }

    #[test]
    fn default_budget_constants_fit_together() {
        // the floor times the most nodes is exactly the budget: a full trim always gets under it
        const { assert!(MIN_SAMPLES_PER_NODE * MAX_NODES <= MAX_SAMPLES_PER_TWIN) };
        let m = TwinModel::new(10_000);
        assert_eq!(m.effective_capacity(), 10_000);
    }

    fn heap_of(m: &TwinModel) -> usize {
        m.nodes
            .iter()
            .flat_map(|n| n.samples.iter())
            .map(|s| s.cost)
            .sum()
    }

    #[test]
    fn a_cut_text_gives_its_memory_back() {
        let mut m = model();
        m.apply("t", &val(&format!("\"{}\"", "x".repeat(256 * 1024))));
        let call = func(&format!(
            r#"[{{"name":"p","value":"{}"}}]"#,
            "y".repeat(256 * 1024)
        ));
        m.apply("f", &call);
        for node in &m.nodes {
            for sample in &node.samples {
                assert!(
                    heap_bytes(&sample.content) <= 2 * MAX_TEXT_BYTES,
                    "{}",
                    node.path
                );
                match &sample.content {
                    Content::Value(Value::Text(t)) => assert_eq!(t.capacity(), t.len()),
                    Content::Parameters(ps) => {
                        assert_eq!(ps.capacity(), ps.len());
                        let Value::Text(t) = &ps[0].value else {
                            panic!()
                        };
                        assert_eq!(t.capacity(), t.len());
                    }
                    other => panic!("{other:?}"),
                }
            }
        }
    }

    #[test]
    fn one_function_sample_is_bounded_even_at_the_limits() {
        let mut m = model();
        let name = "n".repeat(MAX_PARAMETER_NAME_BYTES - 3);
        let text = "ä".repeat(10_000);
        let items: Vec<String> = (0..MAX_PARAMETERS)
            .map(|i| format!(r#"{{"name":"{name}{i:03}","value":"{text}"}}"#))
            .collect();
        assert!(matches!(
            m.apply("f", &func(&format!("[{}]", items.join(",")))),
            Applied::Function { .. }
        ));
        let sample = &m.nodes[0].samples[0];
        let bound = MAX_PARAMETERS * std::mem::size_of::<Parameter>()
            + MAX_PARAMETERS * MAX_PARAMETER_NAME_BYTES
            + MAX_SAMPLE_TEXT_BYTES;
        assert!(heap_bytes(&sample.content) <= bound);
        let Content::Parameters(ps) = &sample.content else {
            panic!()
        };
        let total_text: usize = ps
            .iter()
            .map(|p| match &p.value {
                Value::Text(t) => t.len(),
                _ => 0,
            })
            .sum();
        assert!(total_text <= MAX_SAMPLE_TEXT_BYTES);
        // the first parameters keep the most; the last ones are empty
        let len = |i: usize| match &ps[i].value {
            Value::Text(t) => t.len(),
            _ => unreachable!(),
        };
        assert!(len(0) > len(1) || len(0) >= 4000);
        assert!(len(0) > 0 && len(MAX_PARAMETERS - 1) == 0);
        // names are never cut
        assert!(ps.iter().all(|p| p.name.len() == MAX_PARAMETER_NAME_BYTES));
    }

    #[test]
    fn byte_budget_drops_the_oldest_samples_of_the_written_node_first() {
        let sample_bytes = std::mem::size_of::<Sample>() + MAX_TEXT_BYTES;
        let mut m = TwinModel::with_byte_budget(1000, 10 * sample_bytes);
        let text = format!("\"{}\"", "x".repeat(MAX_TEXT_BYTES));
        m.apply("idle", &val(&text));
        for _ in 0..50 {
            m.apply("busy", &val(&text));
        }
        assert!(m.retained_bytes <= m.max_bytes, "{}", m.retained_bytes);
        assert_eq!(m.retained_bytes, heap_of(&m));
        // the idle node was not touched, the busy one lost the oldest ones
        let nodes = m.nodes();
        assert_eq!(node(&nodes, "idle").sample_count, 1);
        let page = m.samples("busy", 0, usize::MAX).unwrap();
        assert_eq!(page.newest_seq, 50);
        assert!(page.samples.len() <= 9, "{}", page.samples.len());
        assert_eq!(
            page.newest_seq - page.oldest_seq + 1,
            page.samples.len() as u64
        );
        assert_eq!(node(&nodes, "busy").sample_count, 50);
        assert_eq!(
            node(&nodes, "busy").latest.as_ref().unwrap().seq,
            page.newest_seq
        );
        assert_eq!(
            m.retained,
            m.nodes.iter().map(|n| n.samples.len()).sum::<usize>()
        );
    }

    #[test]
    fn byte_budget_halves_all_nodes_when_the_written_node_is_not_enough() {
        let sample_bytes = std::mem::size_of::<Sample>() + MAX_TEXT_BYTES;
        let mut m = TwinModel::with_byte_budget(1000, 20 * sample_bytes);
        let text = format!("\"{}\"", "x".repeat(MAX_TEXT_BYTES));
        // five nodes with four samples each: the budget is just met
        for _ in 0..4 {
            for n in 0..5 {
                m.apply(&format!("n{n}"), &val(&text));
            }
        }
        assert!(m.retained_bytes <= m.max_bytes);
        // many more nodes: the idle ones have to give up samples too
        for n in 5..30 {
            m.apply(&format!("n{n}"), &val(&text));
        }
        assert!(m.retained_bytes <= m.max_bytes.max(30 * sample_bytes));
        assert_eq!(m.retained_bytes, heap_of(&m));
        for n in &m.nodes {
            assert!(!n.samples.is_empty(), "{} keeps its newest sample", n.path);
            assert_eq!(n.samples.back().unwrap().seq, n.total);
        }
        let n0 = m.samples("n0", 0, usize::MAX).unwrap();
        assert_eq!(n0.newest_seq, 4);
        assert!(n0.oldest_seq >= 1 && n0.samples.len() < 4);
    }

    #[test]
    fn hard_bound_is_nodes_times_one_maximal_sample_when_the_budget_is_tiny() {
        // a budget of one byte: every node still keeps its newest sample, nothing else
        let mut m = TwinModel::with_byte_budget(1000, 1);
        let text = format!("\"{}\"", "x".repeat(MAX_TEXT_BYTES));
        for round in 0..3 {
            for n in 0..10 {
                m.apply(&format!("n{n}"), &val(&text));
            }
            for n in &m.nodes {
                assert_eq!(n.samples.len(), 1, "round {round}, {}", n.path);
            }
        }
        assert_eq!(m.retained, 10);
        assert_eq!(m.retained_bytes, heap_of(&m));
        assert!(m.retained_bytes <= 10 * (std::mem::size_of::<Sample>() + MAX_TEXT_BYTES));
        assert_eq!(node(&m.nodes(), "n3").sample_count, 3);
        // function samples at their limit too
        let items: Vec<String> = (0..MAX_PARAMETERS)
            .map(|i| format!(r#"{{"name":"p{i}","value":"{}"}}"#, "z".repeat(5000)))
            .collect();
        for _ in 0..5 {
            m.apply("f", &func(&format!("[{}]", items.join(","))));
        }
        assert_eq!(
            m.nodes
                .iter()
                .find(|n| n.path == "f")
                .unwrap()
                .samples
                .len(),
            1
        );
    }

    #[test]
    fn trimmed_ring_buffers_give_their_memory_back() {
        let mut m = TwinModel::with_budget(10_000, 1000);
        for i in 0..20 {
            m.apply(&format!("n{i}"), &val("1"));
        }
        for _ in 0..2000 {
            m.apply("n0", &val("1"));
        }
        // 20 nodes: the share is 50, so the floor of 100 applies; a full pass trimmed and shrank the rings
        for n in &m.nodes {
            assert!(
                n.samples.capacity() <= 2 * n.samples.len().max(4),
                "{}",
                n.path
            );
        }
    }

    #[test]
    fn a_ring_at_the_byte_budget_does_not_reallocate_on_every_write() {
        let sample_bytes = std::mem::size_of::<Sample>() + MAX_TEXT_BYTES;
        let mut m = TwinModel::with_byte_budget(1000, 50 * sample_bytes);
        let text = format!("\"{}\"", "x".repeat(MAX_TEXT_BYTES));
        for _ in 0..200 {
            m.apply("n", &val(&text));
        }
        assert!(m.retained_bytes <= m.max_bytes);
        let capacity = m.nodes[0].samples.capacity();
        let first_seq = m.nodes[0].samples.front().unwrap().seq;
        for _ in 0..300 {
            m.apply("n", &val(&text));
            // every write drops one sample, but the ring keeps its buffer
            assert_eq!(m.nodes[0].samples.capacity(), capacity);
        }
        assert!(m.nodes[0].samples.front().unwrap().seq > first_seq);
        // a ring with far more room than it needs is still shrunk
        let mut big = TwinModel::with_byte_budget(100_000, usize::MAX);
        for _ in 0..1000 {
            big.apply("n", &val("1"));
        }
        big.max_bytes = 10 * std::mem::size_of::<Sample>();
        big.apply("n", &val("1"));
        assert!(big.nodes[0].samples.capacity() <= 2 * big.nodes[0].samples.len().max(8));
    }

    #[test]
    fn no_pass_over_all_nodes_when_every_node_is_down_to_one_sample() {
        let mut m = TwinModel::with_byte_budget(1000, 1);
        let text = format!("\"{}\"", "x".repeat(MAX_TEXT_BYTES));
        for n in 0..10 {
            m.apply(&format!("n{n}"), &val(&text));
        }
        assert_eq!(m.multi_nodes, 0);
        let passes = m.full_passes;
        for round in 0..20 {
            for n in 0..10 {
                m.apply(&format!("n{n}"), &val(&text));
            }
            assert_eq!(m.full_passes, passes, "round {round}");
        }
        assert!(m.nodes.iter().all(|n| n.samples.len() == 1));
        // the counter is right when a node holds more than one sample again
        m.max_bytes = usize::MAX;
        m.apply("n0", &val(&text));
        assert_eq!(m.multi_nodes, 1);
        m.max_bytes = 1;
        m.apply("n1", &val(&text));
        assert!(m.full_passes > passes);
        assert!(m.nodes.iter().all(|n| n.samples.len() == 1));
        assert_eq!(m.multi_nodes, 0);
    }

    #[test]
    fn parents_come_before_children_in_every_listing() {
        let mut m = model();
        m.apply("a/b/c", &val("1"));
        m.apply("x", &val("1"));
        m.apply("a/z", &val("1"));
        m.apply("a/b", &val("1"));
        for list in [m.nodes(), {
            let mut m2 = TwinModel::new(3);
            m2.apply("p/q", &val("1"));
            m2.take_changed();
            m2.apply("p/q/r/s", &val("1"));
            m2.take_changed()
        }] {
            for (i, n) in list.iter().enumerate() {
                if let Some(parent) = &n.parent {
                    let pos = list.iter().position(|p| &p.path == parent);
                    // in a delta the parent is only listed if it is new or changed itself
                    assert!(pos.is_none_or(|p| p < i), "{} before its parent", n.path);
                }
            }
        }
    }
}
