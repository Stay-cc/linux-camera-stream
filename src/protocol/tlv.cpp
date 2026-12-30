#include "protocol/tlv.h"

#include <stdexcept>

namespace lcsp {

namespace {

uint16_t readBe16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

void putBe16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void putBe32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void putBe64(std::vector<uint8_t>& out, uint64_t v) {
    out.push_back(static_cast<uint8_t>((v >> 56) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 48) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 40) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 32) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void setError(std::string* error, const std::string& msg) {
    if (error) {
        *error = msg;
    }
}

} // namespace

bool parseTlvs(const uint8_t* data, size_t size,
               std::vector<TlvView>& out, std::string* error) {
    out.clear();
    if (size == 0) {
        return true;
    }
    if (data == nullptr) {
        setError(error, "TLV buffer is null");
        return false;
    }

    size_t offset = 0;
    while (offset < size) {
        if (size - offset < 4) {
            setError(error, "truncated TLV header at offset " + std::to_string(offset));
            return false;
        }
        const uint16_t tag = readBe16(data + offset);
        const uint16_t len = readBe16(data + offset + 2);
        const size_t valueOffset = offset + 4;
        if (static_cast<size_t>(len) > size - valueOffset) {
            setError(error, "TLV value exceeds payload at offset " + std::to_string(offset));
            return false;
        }
        TlvView view;
        view.tag = tag;
        view.value = data + valueOffset;
        view.length = len;
        out.push_back(view);
        offset = valueOffset + len;
    }
    return true;
}

const TlvView* findTlv(const std::vector<TlvView>& tlvs, uint16_t tag) {
    for (size_t i = 0; i < tlvs.size(); ++i) {
        if (tlvs[i].tag == tag) {
            return &tlvs[i];
        }
    }
    return nullptr;
}

bool readU8(const TlvView& tlv, uint8_t& out) {
    if (tlv.length != 1 || tlv.value == nullptr) {
        return false;
    }
    out = tlv.value[0];
    return true;
}

bool readU16(const TlvView& tlv, uint16_t& out) {
    if (tlv.length != 2 || tlv.value == nullptr) {
        return false;
    }
    out = readBe16(tlv.value);
    return true;
}

bool readU32(const TlvView& tlv, uint32_t& out) {
    if (tlv.length != 4 || tlv.value == nullptr) {
        return false;
    }
    out = (static_cast<uint32_t>(tlv.value[0]) << 24) |
          (static_cast<uint32_t>(tlv.value[1]) << 16) |
          (static_cast<uint32_t>(tlv.value[2]) << 8) |
          static_cast<uint32_t>(tlv.value[3]);
    return true;
}

bool readU64(const TlvView& tlv, uint64_t& out) {
    if (tlv.length != 8 || tlv.value == nullptr) {
        return false;
    }
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v = (v << 8) | tlv.value[i];
    }
    out = v;
    return true;
}

bool readI32(const TlvView& tlv, int32_t& out) {
    uint32_t u = 0;
    if (!readU32(tlv, u)) {
        return false;
    }
    int64_t s = static_cast<int64_t>(u);
    if (u & 0x80000000u) {
        s -= 0x100000000LL;
    }
    out = static_cast<int32_t>(s);
    return true;
}

bool readString(const TlvView& tlv, std::string& out) {
    if (tlv.length == 0) {
        out.clear();
        return true;
    }
    if (tlv.value == nullptr) {
        return false;
    }
    out.assign(reinterpret_cast<const char*>(tlv.value), tlv.length);
    return true;
}

TlvBuilder::TlvBuilder() {}

TlvBuilder::TlvBuilder(const std::vector<uint8_t>& init) : m_bytes(init) {}

void TlvBuilder::clear() {
    m_bytes.clear();
}

bool TlvBuilder::empty() const {
    return m_bytes.empty();
}

const std::vector<uint8_t>& TlvBuilder::bytes() const {
    return m_bytes;
}

void TlvBuilder::addRaw(uint16_t tag, const uint8_t* data, size_t length) {
    if (length > 0xFFFFu) {
        throw std::length_error("TLV value exceeds 65535 bytes");
    }
    if (length > 0 && data == nullptr) {
        throw std::invalid_argument("TLV value is null");
    }
    putBe16(m_bytes, tag);
    putBe16(m_bytes, static_cast<uint16_t>(length));
    if (length > 0) {
        m_bytes.insert(m_bytes.end(), data, data + length);
    }
}

void TlvBuilder::addU8(uint16_t tag, uint8_t value) {
    addRaw(tag, &value, 1);
}

void TlvBuilder::addU16(uint16_t tag, uint16_t value) {
    std::vector<uint8_t> buf;
    buf.reserve(2);
    putBe16(buf, value);
    addRaw(tag, buf.data(), buf.size());
}

void TlvBuilder::addU32(uint16_t tag, uint32_t value) {
    std::vector<uint8_t> buf;
    buf.reserve(4);
    putBe32(buf, value);
    addRaw(tag, buf.data(), buf.size());
}

void TlvBuilder::addU64(uint16_t tag, uint64_t value) {
    std::vector<uint8_t> buf;
    buf.reserve(8);
    putBe64(buf, value);
    addRaw(tag, buf.data(), buf.size());
}

void TlvBuilder::addI32(uint16_t tag, int32_t value) {
    addU32(tag, static_cast<uint32_t>(value));
}

void TlvBuilder::addString(uint16_t tag, const std::string& value) {
    addRaw(tag, reinterpret_cast<const uint8_t*>(value.data()), value.size());
}

void TlvBuilder::addContainer(uint16_t tag, const TlvBuilder& child) {
    addRaw(tag, child.bytes().data(), child.bytes().size());
}

void TlvBuilder::addContainer(uint16_t tag, const std::vector<uint8_t>& childBytes) {
    addRaw(tag, childBytes.data(), childBytes.size());
}

} // namespace lcsp
