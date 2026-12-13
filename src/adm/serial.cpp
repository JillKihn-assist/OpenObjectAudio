// SPDX-License-Identifier: Apache-2.0
#include "ooa/adm_serial.hpp"

#include "reader_detail.hpp"
#include "xml_arena.hpp"
#include "xml_tree.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <limits>
#include <map>
#include <set>
#include <utility>

namespace ooa {
namespace {

using namespace adm_detail;
using Integer = boost::multiprecision::cpp_int;

constexpr std::string_view adm_uri = "urn:metadata-schema:adm";
constexpr std::string_view xml_uri = "http://www.w3.org/XML/1998/namespace";
constexpr std::string_view default_version = "ITU-R_BS.2076-2";
// BS.2125 allows the fractional S forms in frame times.
constexpr unsigned frame_time_version = 2;

[[noreturn]] void fail(AdmErrorKind kind, AdmStage stage, std::string message, XmlLocation where = {}) {
    AdmDiagnostic diagnostic{kind, stage, std::move(message), std::nullopt, {}, {}, {}, {}};
    if (where.line != 0) {
        diagnostic.byte_offset = where.byte;
        diagnostic.xml_line = where.line;
        diagnostic.xml_column = where.column;
    }
    throw AdmReaderError(std::move(diagnostic));
}

[[noreturn]] void invalid(const XmlTreeNode& node, const std::string& message) {
    throw XmlError(XmlErrorKind::invalid, node.where, message);
}

[[noreturn]] void unsupported(const XmlTreeNode& node, const std::string& message) {
    throw XmlError(XmlErrorKind::unsupported, node.where, message);
}

std::string_view trim(std::string_view text) {
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
    while (!text.empty() && space(text.front()))
        text.remove_prefix(1);
    while (!text.empty() && space(text.back()))
        text.remove_suffix(1);
    return text;
}

std::string key(std::string_view id) {
    std::string out(trim(id));
    for (auto& c : out)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

std::optional<std::uint64_t> integer(std::string_view text) {
    text = trim(text);
    std::uint64_t value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || error != std::errc{} || end != text.data() + text.size())
        return std::nullopt;
    return value;
}

bool hex_digits(std::string_view text) {
    return std::all_of(text.begin(), text.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)); });
}

// The ID attribute of each element type the state tracks by identity.
const char* id_attribute(std::string_view local) {
    static constexpr std::pair<std::string_view, const char*> ids[] = {
        {"audioProgramme", "audioProgrammeID"},     {"audioContent", "audioContentID"},
        {"audioObject", "audioObjectID"},           {"audioPackFormat", "audioPackFormatID"},
        {"audioChannelFormat", "audioChannelFormatID"}, {"audioStreamFormat", "audioStreamFormatID"},
        {"audioTrackFormat", "audioTrackFormatID"}, {"audioTrackUID", "UID"}};
    for (const auto& [name, attribute] : ids)
        if (name == local)
            return attribute;
    return nullptr;
}

// Frame structure elements share the frame's namespace. Attributes in other
// namespaces are ignored; unknown unqualified ones are unsupported.
void check_attributes(const XmlTreeNode& node, std::initializer_list<std::string_view> known) {
    for (const auto& [name, value] : node.attributes) {
        if (name.find(xml_name_separator) != std::string::npos)
            continue;
        if (std::find(known.begin(), known.end(), name) == known.end())
            unsupported(node, "unsupported attribute " + name + " on " + node.local);
    }
}

const std::string& required(const XmlTreeNode& node, std::string_view name) {
    const auto* value = node.attribute(name);
    if (!value)
        invalid(node, node.local + " lacks " + std::string(name));
    return *value;
}

struct Transport {
    std::string id; // Key form.
    std::vector<std::pair<std::uint32_t, std::string>> tracks; // trackID, UID key.
};

struct Frame {
    AdmSerialFrameHeader header;
    ExactSeconds start, duration;
    std::vector<Transport> transports;
    const XmlTreeNode* afe{};
};

Transport read_transport(const XmlTreeNode& node, const std::string& uri, std::uint32_t channels) {
    check_attributes(node, {"transportID", "transportName", "numTracks", "numIDs"});
    Transport transport{key(required(node, "transportID")), {}};
    if (transport.id.empty())
        invalid(node, "empty transportID");
    std::set<std::uint32_t> ids;
    std::size_t tracks = 0;
    for (const auto& track : node.children) {
        if (track.uri != uri)
            continue;
        if (track.local != "audioTrack")
            unsupported(track, "unsupported " + track.local + " in transportTrackFormat");
        check_attributes(track, {"trackID", "formatLabel", "formatDefinition"});
        const auto id = integer(required(track, "trackID"));
        if (!id || *id == 0 || *id > std::numeric_limits<std::uint32_t>::max())
            invalid(track, "invalid trackID");
        if (!ids.insert(static_cast<std::uint32_t>(*id)).second)
            invalid(track, "duplicate trackID");
        if (*id > channels)
            invalid(track, "trackID outside the PCM tracks");
        if (const auto* label = track.attribute("formatLabel"); label && trim(*label) != "0001")
            unsupported(track, "audioTrack is not PCM");
        if (const auto* definition = track.attribute("formatDefinition"); definition && trim(*definition) != "PCM")
            unsupported(track, "audioTrack is not PCM");
        ++tracks;
        for (const auto& ref : track.children) {
            if (ref.uri != uri)
                continue;
            if (ref.local != "audioTrackUIDRef")
                unsupported(ref, "unsupported " + ref.local + " in audioTrack");
            if (!ref.children.empty())
                invalid(ref, "audioTrackUIDRef contains child elements");
            transport.tracks.emplace_back(static_cast<std::uint32_t>(*id), key(ref.text));
        }
    }
    if (const auto* count = node.attribute("numTracks"); count && integer(*count) != tracks)
        invalid(node, "numTracks disagrees with audioTrack elements");
    if (const auto* count = node.attribute("numIDs"); count && integer(*count) != transport.tracks.size())
        invalid(node, "numIDs disagrees with audioTrackUIDRef elements");
    return transport;
}

std::uint64_t frame_counter(const XmlTreeNode& node, std::string_view id) {
    id = trim(id);
    // FF_ and eight hexadecimal digits (eleven in BS.2125-0), plus _zz on a
    // divided frame's chunk.
    if (!id.starts_with("FF_"))
        invalid(node, "invalid frameFormatID");
    id.remove_prefix(3);
    if (id.size() > 3 && id[id.size() - 3] == '_' && hex_digits(id.substr(id.size() - 2)))
        id.remove_suffix(3);
    std::uint64_t counter{};
    if ((id.size() != 8 && id.size() != 11) || !hex_digits(id) ||
        std::from_chars(id.data(), id.data() + id.size(), counter, 16).ec != std::errc{} || counter == 0)
        invalid(node, "invalid frameFormatID");
    return counter;
}

Frame read_frame(const XmlTreeNode& root, const XmlLimits& limits, std::uint32_t channels) {
    if (root.local != "frame" || (!root.uri.empty() && root.uri != adm_uri))
        unsupported(root, "document is not an S-ADM frame");
    check_attributes(root, {"version"});
    if (const auto* version = root.attribute("version")) {
        const auto v = trim(*version);
        if (v != "ITU-R_BS.2125-0" && v != "ITU-R_BS.2125-1")
            unsupported(root, "unsupported S-ADM version " + std::string(v));
    }
    const auto& uri = root.uri;
    const XmlTreeNode* header{};
    Frame frame;
    for (const auto& child : root.children) {
        if (child.local == "audioFormatExtended" && child.uri != uri) {
            if (frame.afe)
                invalid(child, "multiple audioFormatExtended elements");
            frame.afe = &child;
            continue;
        }
        if (child.uri != uri)
            continue;
        if (child.local == "frameHeader") {
            if (header)
                invalid(child, "multiple frameHeader elements");
            header = &child;
        } else if (child.local == "audioFormatExtended" || child.local == "coreMetadata") {
            if (frame.afe)
                invalid(child, "multiple audioFormatExtended elements");
            const XmlTreeNode* afe = &child;
            if (child.local == "coreMetadata") {
                const auto in = [&](const XmlTreeNode& parent, std::string_view name) -> const XmlTreeNode* {
                    const XmlTreeNode* found{};
                    for (const auto& n : parent.children)
                        if (n.local == name) {
                            if (found)
                                invalid(n, "multiple " + n.local + " elements");
                            found = &n;
                        }
                    return found;
                };
                const auto* format = in(child, "format");
                afe = format ? in(*format, "audioFormatExtended") : nullptr;
                if (!afe)
                    invalid(child, "coreMetadata lacks format/audioFormatExtended");
            }
            frame.afe = afe;
        } else {
            unsupported(child, "unsupported " + child.local + " in frame");
        }
    }
    if (!header)
        invalid(root, "frame lacks frameHeader");
    if (frame.afe && !frame.afe->uri.empty() && frame.afe->uri != adm_uri &&
        !frame.afe->uri.starts_with("urn:ebu:metadata-schema:ebuCore"))
        unsupported(*frame.afe, "audioFormatExtended in an unknown namespace");

    const XmlTreeNode* format{};
    for (const auto& child : header->children) {
        if (child.uri != uri || child.local == "profileList")
            continue;
        if (child.local == "frameFormat") {
            if (format)
                invalid(child, "multiple frameFormat elements");
            format = &child;
        } else if (child.local == "transportTrackFormat") {
            frame.transports.push_back(read_transport(child, uri, channels));
        } else {
            unsupported(child, "unsupported " + child.local + " in frameHeader");
        }
    }
    if (!format)
        invalid(*header, "frameHeader lacks frameFormat");
    check_attributes(*format, {"frameFormatID", "start", "duration", "type", "timeReference", "flowID",
                               "countToFull", "numMetadataChunks", "countToSameChunk"});
    auto& h = frame.header;
    h.frame_format_id = trim(required(*format, "frameFormatID"));
    h.counter = frame_counter(*format, h.frame_format_id);
    const auto type = trim(required(*format, "type"));
    if (type == "header")
        h.type = AdmSerialFrameType::header;
    else if (type == "full")
        h.type = AdmSerialFrameType::full;
    else if (type == "intermediate")
        h.type = AdmSerialFrameType::intermediate;
    else if (type == "divided")
        h.type = AdmSerialFrameType::divided;
    else if (type == "all")
        h.type = AdmSerialFrameType::all;
    else
        invalid(*format, "invalid frame type");
    if (h.type == AdmSerialFrameType::divided)
        unsupported(*format, "divided S-ADM frames are unsupported");
    if (const auto* reference = format->attribute("timeReference")) {
        const auto value = trim(*reference);
        if (value == "local")
            unsupported(*format, "timeReference local is unsupported");
        if (value != "total")
            invalid(*format, "invalid timeReference");
    }
    if (const auto* flow = format->attribute("flowID"))
        h.flow_id = std::string(trim(*flow));
    if (const auto* count = format->attribute("countToFull")) {
        h.count_to_full = integer(*count);
        if (!h.count_to_full)
            invalid(*format, "invalid countToFull");
    }
    for (const char* name : {"numMetadataChunks", "countToSameChunk"})
        if (const auto* count = format->attribute(name); count && !integer(*count))
            invalid(*format, std::string("invalid ") + name);
    h.start = required(*format, "start");
    h.duration = required(*format, "duration");
    frame.start = parse_source_time(trim(h.start), false, frame_time_version, limits, format->where).seconds;
    const auto duration = trim(h.duration);
    frame.duration = parse_source_time(duration, duration.find(':') == std::string_view::npos,
                                       frame_time_version, limits, format->where)
                         .seconds;
    if (frame.duration <= ExactSeconds{})
        invalid(*format, "frame duration must be positive");

    for (const auto& child : format->children) {
        if (child.uri != uri)
            continue;
        if (child.local != "changedIDs")
            unsupported(child, "unsupported " + child.local + " in frameFormat");
        for (const auto& ref : child.children) {
            if (ref.uri != uri)
                continue;
            static constexpr std::string_view refs[] = {
                "audioChannelFormatIDRef", "audioPackFormatIDRef",   "audioTrackUIDRef",
                "audioTrackFormatIDRef",   "audioStreamFormatIDRef", "audioObjectIDRef",
                "audioContentIDRef",       "audioProgrammeIDRef"};
            if (std::find(std::begin(refs), std::end(refs), ref.local) == std::end(refs))
                unsupported(ref, "unsupported " + ref.local + " in changedIDs");
            check_attributes(ref, {"status"});
            const auto status = trim(required(ref, "status"));
            AdmSerialChange change{std::string(trim(ref.text)), {}};
            if (status == "new")
                change.status = AdmSerialChangeStatus::added;
            else if (status == "changed")
                change.status = AdmSerialChangeStatus::changed;
            else if (status == "extended")
                change.status = AdmSerialChangeStatus::extended;
            else if (status == "expired")
                change.status = AdmSerialChangeStatus::expired;
            else
                invalid(ref, "invalid changedIDs status");
            if (change.id.empty() || !ref.children.empty())
                invalid(ref, "invalid changedIDs reference");
            h.changes.push_back(std::move(change));
        }
    }
    return frame;
}

// Gives the ADM namespace one spelling so frames may use any accepted one.
void canonical_namespace(XmlTreeNode& node, const std::string& uri) {
    if (node.uri == uri)
        node.uri = adm_uri;
    for (auto& child : node.children)
        canonical_namespace(child, uri);
}

struct Block {
    std::string key;
    std::optional<ExactSeconds> rtime;
    XmlTreeNode node;
};

struct Channel {
    XmlTreeNode shell; // The channel without its blocks.
    std::vector<Block> blocks;
    std::optional<XmlTreeNode> initial; // initializeBlock="1"
    bool pruned{};                     // Earlier blocks were dropped.
};

struct State {
    std::vector<std::pair<std::string, std::string>> afe_attributes;
    std::map<std::string, XmlTreeNode> elements; // Keyed, except channels.
    std::map<std::string, Channel> channels;
    std::vector<XmlTreeNode> others; // Unkeyed children of audioFormatExtended.
    std::optional<Transport> transport;
    std::set<std::string> expired_uids;

    unsigned version() const {
        // Other spellings are reported when the accumulated document is parsed.
        for (const auto& [name, value] : afe_attributes)
            if (const auto v = trim(value); name == "version" && !v.empty() && v.back() >= '0' && v.back() <= '9')
                return static_cast<unsigned>(v.back() - '0');
        return 2;
    }
};

std::optional<ExactSeconds> node_time(const XmlTreeNode& node, std::string_view name, unsigned version,
                                      const XmlLimits& limits) {
    const auto* text = node.attribute(name);
    if (!text)
        return std::nullopt;
    return parse_source_time(trim(*text), false, version, limits, node.where).seconds;
}

void add_block(Channel& channel, XmlTreeNode node, const State& state, const XmlLimits& limits) {
    const auto flag = std::find_if(node.attributes.begin(), node.attributes.end(),
                                   [](const auto& a) { return a.first == "initializeBlock"; });
    if (flag != node.attributes.end()) {
        const auto value = trim(flag->second);
        if (value != "0" && value != "1")
            invalid(node, "initializeBlock requires 0 or 1");
        const bool initial = value == "1";
        node.attributes.erase(flag);
        if (initial) {
            channel.initial = std::move(node);
            return;
        }
    }
    // Blocks merge by ID, so the ID must name the same block across frames.
    const auto* id = node.attribute("audioBlockFormatID");
    if (!id || key(*id).empty())
        invalid(node, "audioBlockFormat lacks audioBlockFormatID");
    Block block;
    block.key = key(*id);
    block.rtime = node_time(node, "rtime", state.version(), limits);
    block.node = std::move(node);
    const auto same = std::find_if(channel.blocks.begin(), channel.blocks.end(),
                                   [&](const Block& b) { return b.key == block.key; });
    if (same != channel.blocks.end())
        *same = std::move(block);
    else
        channel.blocks.push_back(std::move(block));
}

Channel split_channel(XmlTreeNode node, const State& state, const XmlLimits& limits) {
    Channel channel;
    std::vector<XmlTreeNode> blocks;
    for (auto& child : node.children) {
        if (child.uri == adm_uri && child.local == "audioBlockFormat")
            blocks.push_back(std::move(child));
        else
            channel.shell.children.push_back(std::move(child));
    }
    node.children.clear();
    channel.shell.uri = std::move(node.uri);
    channel.shell.local = std::move(node.local);
    channel.shell.attributes = std::move(node.attributes);
    channel.shell.text = std::move(node.text);
    channel.shell.where = node.where;
    for (auto& block : blocks)
        add_block(channel, std::move(block), state, limits);
    return channel;
}

// Applies a frame's audioFormatExtended. Replace starts from no elements;
// otherwise elements replace those with the same ID and channel blocks merge
// by block ID. carry keeps the blocks of continuing channels on replacement.
void apply(State& state, const Frame& frame, bool replace, bool carry, const XmlLimits& limits) {
    State old;
    if (replace) {
        old = std::move(state);
        state = State{};
    }
    if (frame.afe) {
        XmlTreeNode afe = *frame.afe;
        if (!trim(afe.text).empty())
            invalid(afe, "unexpected text in audioFormatExtended");
        canonical_namespace(afe, frame.afe->uri);
        if (replace || !afe.attributes.empty())
            state.afe_attributes = std::move(afe.attributes);
        // Unkeyed children, such as tagList, replace those of the same name.
        std::set<std::pair<std::string, std::string>> fresh;
        for (auto& child : afe.children) {
            const auto* attribute = child.uri == adm_uri ? id_attribute(child.local) : nullptr;
            if (!attribute) {
                if (fresh.emplace(child.uri, child.local).second)
                    std::erase_if(state.others, [&](const XmlTreeNode& n) {
                        return n.uri == child.uri && n.local == child.local;
                    });
                state.others.push_back(std::move(child));
                continue;
            }
            const auto* id = child.attribute(attribute);
            if (!id || key(*id).empty())
                invalid(child, child.local + " lacks " + attribute);
            auto element_key = key(*id);
            if (child.local == "audioChannelFormat") {
                if (element_key.size() != 11 || !element_key.starts_with("AC_") ||
                    !hex_digits(std::string_view(element_key).substr(3)))
                    invalid(child, "invalid audioChannelFormatID");
                auto incoming = split_channel(std::move(child), state, limits);
                auto [it, inserted] = state.channels.try_emplace(element_key);
                auto& channel = it->second;
                const Channel* previous = &channel;
                if (inserted && carry) {
                    const auto found = old.channels.find(element_key);
                    previous = found == old.channels.end() ? nullptr : &found->second;
                    if (previous)
                        channel = *previous;
                } else if (inserted) {
                    previous = nullptr;
                }
                // A channel resent without its other children keeps them.
                if (!previous || !incoming.shell.children.empty())
                    channel.shell = std::move(incoming.shell);
                else
                    channel.shell.attributes = std::move(incoming.shell.attributes);
                if (incoming.initial)
                    channel.initial = std::move(incoming.initial);
                for (auto& block : incoming.blocks) {
                    const auto same = std::find_if(channel.blocks.begin(), channel.blocks.end(),
                                                   [&](const Block& b) { return b.key == block.key; });
                    if (same != channel.blocks.end())
                        *same = std::move(block);
                    else
                        channel.blocks.push_back(std::move(block));
                }
            } else {
                if (child.local == "audioTrackUID")
                    state.expired_uids.erase(element_key);
                state.elements.insert_or_assign(std::move(element_key), std::move(child));
            }
        }
    } else if (replace) {
        state.afe_attributes.clear();
    }
    for (const auto& change : frame.header.changes) {
        if (change.status != AdmSerialChangeStatus::expired)
            continue;
        const auto id = key(change.id);
        state.elements.erase(id);
        state.channels.erase(id);
        if (id.starts_with("ATU_"))
            state.expired_uids.insert(id);
    }
}

void select_transport(State& state, const Frame& frame, const std::optional<std::string>& wanted,
                      const XmlTreeNode& root) {
    if (frame.transports.empty())
        return;
    const Transport* chosen{};
    if (wanted) {
        const auto id = key(*wanted);
        for (const auto& t : frame.transports)
            if (t.id == id)
                chosen = &t;
        if (!chosen)
            throw XmlError(XmlErrorKind::invalid, root.where, "frame lacks the selected transportTrackFormat");
    } else if (frame.transports.size() == 1) {
        chosen = &frame.transports.front();
    } else {
        throw XmlError(XmlErrorKind::unsupported, root.where,
                       "several transportTrackFormat elements need a selected transportID");
    }
    std::set<std::string> uids;
    for (const auto& [track, uid] : chosen->tracks)
        if (!uids.insert(uid).second)
            throw XmlError(XmlErrorKind::invalid, root.where, "audioTrackUID " + uid + " on several tracks");
    state.transport = *chosen;
}

std::string escape(std::string_view text, bool attribute) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += attribute ? "&quot;" : "\""; break;
        case '\r': out += "&#13;"; break;
        case '\n': out += attribute ? "&#10;" : "\n"; break;
        case '\t': out += attribute ? "&#9;" : "\t"; break;
        default: out += c;
        }
    }
    return out;
}

struct Writer {
    std::string out;
    std::size_t limit;

    void put(std::string_view text) {
        if (text.size() > limit - out.size())
            throw XmlError(XmlErrorKind::resource_limit, {}, "accumulated S-ADM AXML byte budget");
        out += text;
    }

    // Every element is written unprefixed, declaring the default namespace
    // where it changes. Qualified attributes take local prefixes.
    void start(const XmlTreeNode& node, std::string_view scope,
               const std::vector<std::pair<std::string, std::string>>& attributes) {
        put("<");
        put(node.local);
        if (node.uri != scope) {
            put(" xmlns=\"");
            put(escape(node.uri, true));
            put("\"");
        }
        std::size_t prefixes = 0;
        for (const auto& [name, value] : attributes) {
            const auto split = name.find(xml_name_separator);
            put(" ");
            if (split == std::string::npos) {
                put(name);
            } else if (std::string_view(name).substr(0, split) == xml_uri) {
                put("xml:");
                put(std::string_view(name).substr(split + 1));
            } else {
                const auto prefix = "a" + std::to_string(prefixes++);
                put("xmlns:" + prefix + "=\"");
                put(escape(std::string_view(name).substr(0, split), true));
                put("\" " + prefix + ":");
                put(std::string_view(name).substr(split + 1));
            }
            put("=\"");
            put(escape(value, true));
            put("\"");
        }
        put(">");
    }

    void element(const XmlTreeNode& node, std::string_view scope) {
        start(node, scope, node.attributes);
        if (node.children.empty() || !trim(node.text).empty())
            put(escape(node.text, false));
        for (const auto& child : node.children)
            element(child, node.uri);
        put("</");
        put(node.local);
        put(">");
    }
};

std::string block_id(std::string_view channel, std::size_t index) {
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string counter(8, '0');
    for (auto i = counter.size(); i-- > 0; index >>= 4)
        counter[i] = digits[index & 15];
    return "AB_" + std::string(channel.substr(3, 8)) + "_" + counter;
}

void set_attribute(XmlTreeNode& node, std::string_view name, std::string value) {
    for (auto& [key, old] : node.attributes)
        if (key == name) {
            old = std::move(value);
            return;
        }
    node.attributes.emplace_back(name, std::move(value));
}

// The accumulated state as a standalone audioFormatExtended document. Blocks
// are ordered by rtime and renumbered from one; an initialization block
// becomes a zero-length predecessor of a channel's first block when nothing
// earlier is known.
std::string serialize(const State& state, std::size_t limit) {
    Writer w{{}, limit};
    XmlTreeNode afe;
    afe.uri = adm_uri;
    afe.local = "audioFormatExtended";
    auto attributes = state.afe_attributes;
    if (std::none_of(attributes.begin(), attributes.end(), [](const auto& a) { return a.first == "version"; }))
        attributes.emplace_back("version", default_version);
    w.put("<?xml version=\"1.0\" encoding=\"UTF-8\"?>");
    w.start(afe, {}, attributes);
    for (const auto& node : state.others)
        w.element(node, adm_uri);
    for (const auto& [id, node] : state.elements)
        w.element(node, adm_uri);
    for (const auto& [id, channel] : state.channels) {
        XmlTreeNode node = channel.shell;
        std::vector<XmlTreeNode> blocks;
        if (channel.initial && !channel.pruned && !channel.blocks.empty() && channel.blocks.front().rtime) {
            auto first = *channel.initial;
            set_attribute(first, "rtime", *channel.blocks.front().node.attribute("rtime"));
            set_attribute(first, "duration", "00:00:00.00000");
            blocks.push_back(std::move(first));
        }
        for (const auto& block : channel.blocks)
            blocks.push_back(block.node);
        for (std::size_t i = 0; i < blocks.size(); ++i) {
            set_attribute(blocks[i], "audioBlockFormatID", block_id(id, i + 1));
            node.children.push_back(std::move(blocks[i]));
        }
        w.element(node, adm_uri);
    }
    w.put("</audioFormatExtended>");
    return std::move(w.out);
}

std::string child_text(const XmlTreeNode& node, std::string_view local) {
    for (const auto& child : node.children)
        if (child.uri == adm_uri && child.local == local)
            return std::string(trim(child.text));
    return {};
}

std::vector<ChnaEntry> chna(const State& state, const XmlTreeNode& root) {
    std::vector<ChnaEntry> rows;
    if (!state.transport)
        throw XmlError(XmlErrorKind::invalid, root.where, "no transportTrackFormat binds the PCM tracks");
    for (const auto& [track, uid] : state.transport->tracks) {
        if (state.expired_uids.contains(uid))
            continue;
        const auto found = state.elements.find(uid);
        if (found == state.elements.end())
            throw XmlError(XmlErrorKind::invalid, root.where,
                           "transport references " + uid + " without an audioTrackUID");
        ChnaEntry row;
        row.track_index = track;
        row.uid = uid;
        row.row = static_cast<std::uint32_t>(rows.size());
        row.track_ref = child_text(found->second, "audioTrackFormatIDRef");
        if (row.track_ref.empty()) {
            row.track_ref = child_text(found->second, "audioChannelFormatIDRef");
            row.track_ref = row.track_ref.empty() ? std::string(unassigned_track_format) : row.track_ref + "_00";
        }
        row.pack_ref = child_text(found->second, "audioPackFormatIDRef");
        rows.push_back(std::move(row));
    }
    return rows;
}

// Programme time of the selected (or first) audioProgramme's start.
ExactSeconds programme_origin(const State& state, const std::optional<std::string>& programme,
                              const XmlLimits& limits) {
    const XmlTreeNode* node{};
    if (programme) {
        const auto found = state.elements.find(key(*programme));
        node = found == state.elements.end() ? nullptr : &found->second;
    } else {
        const auto found = state.elements.lower_bound("APR_");
        if (found != state.elements.end() && found->first.starts_with("APR_"))
            node = &found->second;
    }
    if (!node)
        return {};
    return node_time(*node, "start", state.version(), limits).value_or(ExactSeconds{});
}

// Drops blocks wholly before the frame for every object that may use them,
// keeping the block in effect and its predecessor.
void prune(State& state, const ExactSeconds& relative_start, const XmlLimits& limits) {
    ExactSeconds latest{};
    for (const auto& [id, node] : state.elements)
        if (id.starts_with("AO_"))
            latest = std::max(latest, node_time(node, "start", state.version(), limits).value_or(ExactSeconds{}));
    const auto threshold = relative_start - latest;
    for (auto& [id, channel] : state.channels) {
        auto& blocks = channel.blocks;
        if (std::any_of(blocks.begin(), blocks.end(), [](const Block& b) { return !b.rtime; }))
            continue;
        std::stable_sort(blocks.begin(), blocks.end(),
                         [](const Block& a, const Block& b) { return *a.rtime < *b.rtime; });
        const auto current = std::upper_bound(blocks.begin(), blocks.end(), threshold,
                                              [](const ExactSeconds& t, const Block& b) { return t < *b.rtime; });
        const auto kept = std::distance(blocks.begin(), current);
        if (kept > 2) {
            blocks.erase(blocks.begin(), current - 2);
            channel.pruned = true;
        }
    }
}

std::int64_t whole_samples(const ExactSeconds& seconds, std::uint32_t rate, const XmlTreeNode& node,
                           const char* what) {
    const auto samples = seconds * ExactSeconds(rate);
    if (samples.denominator() != 1)
        invalid(node, std::string("frame ") + what + " is not on a sample boundary");
    if (samples.numerator() < 0 || samples.numerator() > std::numeric_limits<std::int64_t>::max())
        invalid(node, std::string("frame ") + what + " outside the sample timeline");
    return samples.numerator().convert_to<std::int64_t>();
}

std::uint32_t frame_capacity(std::uint32_t channels, const AdmReaderLimits& limits) {
    const std::size_t per_frame = 2 * (std::size_t{channels} + 1) * sizeof(float);
    const auto capacity = limits.max_pcm_bytes_per_read / per_frame;
    if (capacity == 0)
        fail(AdmErrorKind::resource_limit, AdmStage::reader, "ADM PCM payload limit cannot hold one frame");
    return static_cast<std::uint32_t>(std::min<std::size_t>(capacity, std::numeric_limits<std::uint32_t>::max()));
}

SignalId adm_signal(const SceneElement& element) {
    if (const auto* object = std::get_if<MonoObject>(&element.content))
        return object->signal;
    return std::get<AdmDirectSpeaker>(element.content).signal;
}

} // namespace

struct AdmSerialReader::Impl {
    AdmSerialOptions options;
    XmlLimits xml_limits;
    std::uint32_t max_frames;

    // Continuous metadata, present while locked.
    std::optional<State> state;
    std::shared_ptr<const ParsedDocument> document;
    std::optional<CompiledTimeline> timeline;
    std::shared_ptr<const AdmMetadata> metadata;
    std::map<SignalId, std::optional<std::uint32_t>> tracks;

    // The previous frame, for continuity.
    std::optional<std::uint64_t> counter;
    std::optional<std::string> flow;
    ExactSeconds end;
    ExactSeconds origin; // The previous frame's programme start.
    bool pushed{}; // Any frame was accepted.
    std::uint64_t epoch;

    // The current frame's PCM.
    std::int64_t start_sample{};
    std::uint32_t sample_count{}, consumed{};
    bool waiting{};

    explicit Impl(AdmSerialOptions o)
        : options(std::move(o)),
          xml_limits{options.limits.max_axml_bytes, options.limits.max_xml_depth, options.limits.max_xml_nodes,
                     options.limits.max_graph_depth, options.limits.max_expanded_paths,
                     options.limits.max_time_digits, options.limits.max_xml_expanded_name_bytes},
          max_frames(frame_capacity(options.channels, options.limits)), epoch(options.epoch) {}

    void unlock() noexcept {
        state.reset();
        document.reset();
        timeline.reset();
        metadata.reset();
        tracks.clear();
    }

    void compile(bool rebuild, std::uint64_t frame_end, const XmlTreeNode& root) {
        const auto& limits = options.limits;
        if (rebuild || !document) {
            auto axml = serialize(*state, limits.max_axml_bytes);
            auto rows = chna(*state, root);
            try {
                document = std::make_shared<const ParsedDocument>(
                    parse_document(std::move(axml), rows, xml_limits));
            } catch (const XmlError& error) {
                fail(public_kind(error.kind), AdmStage::xml,
                     std::string("accumulated S-ADM metadata: ") + error.what());
            }
        }
        const PcmFormat pcm{options.sample_rate, options.channels, 32, frame_end, true, 0};
        const auto staged = [&](AdmStage stage, auto&& operation) {
            try {
                return operation();
            } catch (const BindingError& error) {
                fail(public_kind(error.kind), stage, error.what());
            }
        };
        auto presentation = staged(AdmStage::binding, [&] {
            return compile_presentation(document, pcm, options.programme_id, {limits.max_binding_work});
        });
        timeline = staged(AdmStage::timeline, [&] {
            return compile_timeline(std::move(presentation),
                                    {limits.max_compiled_blocks, limits.max_compiled_items,
                                     limits.max_endpoint_checks, limits.max_frame_metadata_bytes});
        });
        metadata = make_metadata(*timeline);
        tracks.clear();
        for (const auto& element : metadata->elements)
            tracks.try_emplace(element.signal, element.physical_track);
    }

    AdmSerialFrame push(std::string_view text) {
        try {
            return apply_frame(text);
        } catch (const XmlError& error) {
            fail(public_kind(error.kind), AdmStage::xml, error.what(), error.where);
        }
    }

    AdmSerialFrame apply_frame(std::string_view text) {
        const auto root = read_xml_tree(text, xml_limits);
        const auto frame = read_frame(root, xml_limits, options.channels);
        const auto& header = frame.header;
        const bool contiguous = counter && *counter + 1 == header.counter && flow == header.flow_id &&
                                end == frame.start;
        const bool continuous = state && contiguous;
        const bool complete = header.type != AdmSerialFrameType::intermediate;
        // A continuous frame that changes nothing keeps the compiled document.
        const bool rebuild = !continuous || complete || frame.afe || !frame.transports.empty() ||
                             !header.changes.empty();

        std::optional<State> next;
        if (continuous || complete) {
            if (rebuild) {
                next = continuous ? *state : State{};
                apply(*next, frame, complete, continuous, xml_limits);
                select_transport(*next, frame, options.transport_id, root);
                if (complete && frame.transports.empty())
                    invalid(root, "a complete frame lacks a transportTrackFormat");
            } else {
                next = std::move(state);
            }
        }
        const auto programme_start = next ? programme_origin(*next, options.programme_id, xml_limits) : origin;
        const auto start = whole_samples(frame.start - programme_start, options.sample_rate, root, "start");
        const auto samples = whole_samples(frame.duration, options.sample_rate, root, "duration");
        if (samples > std::numeric_limits<std::uint32_t>::max() ||
            start > std::numeric_limits<std::int64_t>::max() - samples)
            unsupported(root, "frame duration exceeds the sample timeline or one read");
        const auto count = static_cast<std::uint32_t>(samples);

        AdmSerialFrame result{header, {}, {}};
        result.header.start_sample = start;
        result.header.sample_count = count;
        result.header.transport_tracks = !frame.transports.empty();
        if (next) {
            if (rebuild)
                prune(*next, frame.start - programme_start, xml_limits);
            state = std::move(next);
            compile(rebuild, static_cast<std::uint64_t>(start) + count, root);
            result.status = continuous || !pushed ? AdmSerialStatus::presented : AdmSerialStatus::resynchronised;
            waiting = false;
        } else {
            unlock();
            result.status = AdmSerialStatus::waiting;
            waiting = true;
        }
        // The scenes of a frame that does not continue the previous one, or
        // that moves the sample clock to another programme start, start a
        // new epoch.
        if (pushed && (!contiguous || programme_start != origin))
            ++epoch;
        origin = programme_start;
        pushed = true;
        counter = header.counter;
        flow = header.flow_id;
        end = frame.start + frame.duration;
        start_sample = start;
        sample_count = count;
        consumed = 0;
        result.epoch = epoch;
        return result;
    }

    std::shared_ptr<const SceneFrame> read(const float* interleaved, std::uint32_t frames) {
        if (consumed == sample_count)
            return {};
        if (frames == 0 || !interleaved)
            fail(AdmErrorKind::invalid_argument, AdmStage::reader, "S-ADM read requires PCM and positive capacity");
        const auto position = start_sample + consumed;
        auto count = std::min({frames, sample_count - consumed, max_frames});
        SceneFrameData data;
        if (!waiting && timeline) {
            const auto readable = static_cast<std::int64_t>(timeline->presentation().readable_frames);
            if (position < readable) {
                auto plan = [&] {
                    try {
                        return timeline->plan_frame(position, static_cast<std::uint32_t>(
                                                                  std::min<std::int64_t>(count, readable - position)));
                    } catch (const BindingError& error) {
                        fail(public_kind(error.kind), AdmStage::timeline, error.what());
                    }
                }();
                count = plan.sample_count;
                data.elements = std::move(plan.elements);
            }
        }
        data.info = {epoch, options.sample_rate, position, count, {}};
        std::set<SignalId> signals;
        for (const auto& element : data.elements)
            signals.insert(adm_signal(element));
        const std::size_t channels = options.channels;
        for (const auto signal : signals) {
            SignalPlane plane{signal, std::vector<float>(count)};
            if (const auto track = tracks.at(signal)) {
                const std::size_t channel = *track - 1;
                for (std::size_t i = 0; i < count; ++i)
                    plane.samples[i] = interleaved[i * channels + channel];
            }
            data.planes.push_back(std::move(plane));
        }
        auto result = SceneFrame::create(data);
        if (!result)
            fail(AdmErrorKind::invalid_data, AdmStage::reader,
                 "S-ADM PCM or metadata produced an invalid scene frame (FrameError " +
                     std::to_string(static_cast<unsigned>(result.error)) + ")");
        consumed += count;
        return std::move(result.frame);
    }
};

AdmSerialReader::AdmSerialReader(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
AdmSerialReader::~AdmSerialReader() noexcept = default;

std::unique_ptr<AdmSerialReader> AdmSerialReader::create(AdmSerialOptions options) {
    if (options.sample_rate == 0 || options.channels == 0)
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, "S-ADM reader requires a sample rate and PCM tracks");
    const auto& l = options.limits;
    for (const auto value : {l.max_axml_bytes, l.max_xml_expanded_name_bytes, l.max_xml_nodes, l.max_xml_depth,
                             l.max_graph_depth, l.max_expanded_paths, l.max_time_digits, l.max_binding_work,
                             l.max_compiled_blocks, l.max_compiled_items, l.max_endpoint_checks,
                             l.max_frame_metadata_bytes, l.max_pcm_bytes_per_read})
        if (value == 0)
            fail(AdmErrorKind::invalid_argument, AdmStage::reader, "ADM reader limits must be positive");
    return std::unique_ptr<AdmSerialReader>(new AdmSerialReader(std::make_unique<Impl>(std::move(options))));
}

AdmSerialFrame AdmSerialReader::push(std::string_view frame) {
    auto& state = *impl_;
    if (state.consumed != state.sample_count)
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, "S-ADM frame pushed before the previous PCM was read");
    try {
        return state.push(frame);
    } catch (...) {
        // The flow is no longer known to be continuous.
        state.unlock();
        state.counter.reset();
        state.sample_count = state.consumed = 0;
        throw;
    }
}

std::shared_ptr<const SceneFrame> AdmSerialReader::read(const float* interleaved, std::uint32_t max_frames) {
    return impl_->read(interleaved, max_frames);
}

std::uint32_t AdmSerialReader::remaining() const noexcept { return impl_->sample_count - impl_->consumed; }

void AdmSerialReader::reset() noexcept {
    auto& state = *impl_;
    state.unlock();
    state.counter.reset();
    state.sample_count = state.consumed = 0;
}

std::shared_ptr<const AdmMetadata> AdmSerialReader::metadata() const noexcept { return impl_->metadata; }

} // namespace ooa
