#include "blackbox/contracts/document.hpp"

#include <stdexcept>
#include <utility>

namespace blackbox::contracts {

namespace {

[[noreturn]] void throw_kind_error(NodeKind expected, NodeKind actual) {
    throw std::logic_error(std::string("Node accessed as ") + std::string(to_string(expected)) + " but holds " +
                           std::string(to_string(actual)));
}

}  // namespace

std::string_view to_string(NodeKind kind) noexcept {
    switch (kind) {
        case NodeKind::null:
            return "null";
        case NodeKind::boolean:
            return "boolean";
        case NodeKind::integer:
            return "integer";
        case NodeKind::floating:
            return "float";
        case NodeKind::string:
            return "string";
        case NodeKind::sequence:
            return "sequence";
        case NodeKind::mapping:
            return "mapping";
    }
    return "unknown";
}

Node Node::make_null(SourceLocation location) {
    Node node;
    node.location_ = location;
    return node;
}

Node Node::make_bool(bool value, SourceLocation location) {
    Node node;
    node.kind_ = NodeKind::boolean;
    node.boolean_ = value;
    node.location_ = location;
    return node;
}

Node Node::make_integer(std::int64_t value, SourceLocation location) {
    Node node;
    node.kind_ = NodeKind::integer;
    node.integer_ = value;
    node.location_ = location;
    return node;
}

Node Node::make_float(double value, SourceLocation location) {
    Node node;
    node.kind_ = NodeKind::floating;
    node.floating_ = value;
    node.location_ = location;
    return node;
}

Node Node::make_string(std::string value, SourceLocation location) {
    Node node;
    node.kind_ = NodeKind::string;
    node.string_ = std::move(value);
    node.location_ = location;
    return node;
}

Node Node::make_sequence(std::vector<Node> items, SourceLocation location) {
    Node node;
    node.kind_ = NodeKind::sequence;
    node.items_ = std::move(items);
    node.location_ = location;
    return node;
}

Node Node::make_mapping(std::vector<Member> members, SourceLocation location) {
    Node node;
    node.kind_ = NodeKind::mapping;
    node.members_ = std::move(members);
    node.location_ = location;
    return node;
}

bool Node::as_bool() const {
    if (kind_ != NodeKind::boolean) {
        throw_kind_error(NodeKind::boolean, kind_);
    }
    return boolean_;
}

std::int64_t Node::as_integer() const {
    if (kind_ != NodeKind::integer) {
        throw_kind_error(NodeKind::integer, kind_);
    }
    return integer_;
}

double Node::as_float() const {
    if (kind_ != NodeKind::floating) {
        throw_kind_error(NodeKind::floating, kind_);
    }
    return floating_;
}

const std::string& Node::as_string() const {
    if (kind_ != NodeKind::string) {
        throw_kind_error(NodeKind::string, kind_);
    }
    return string_;
}

const std::vector<Node>& Node::items() const {
    if (kind_ != NodeKind::sequence) {
        throw_kind_error(NodeKind::sequence, kind_);
    }
    return items_;
}

const std::vector<Member>& Node::members() const {
    if (kind_ != NodeKind::mapping) {
        throw_kind_error(NodeKind::mapping, kind_);
    }
    return members_;
}

const Node* Node::find(std::string_view key) const noexcept {
    if (kind_ != NodeKind::mapping) {
        return nullptr;
    }
    for (const Member& member : members_) {
        if (member.key == key) {
            return &member.value;
        }
    }
    return nullptr;
}

}  // namespace blackbox::contracts
