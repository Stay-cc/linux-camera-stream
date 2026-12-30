#ifndef LCSP_TLV_H
#define LCSP_TLV_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace lcsp {

// TLV 视图：value 指向原始 payload 缓冲区，生命周期跟随原始缓冲区。
struct TlvView {
    uint16_t tag;
    const uint8_t* value;
    uint16_t length;
};

// 解析 payload 里的连续 TLV：
//   tag(2B BE) + length(2B BE) + value(length B)
// 解析成功返回 true；格式非法（越界、截断）返回 false。
bool parseTlvs(const uint8_t* data, size_t size,
               std::vector<TlvView>& out, std::string* error = nullptr);

// 查找第一个 tag 对应的视图；找不到返回 nullptr。
const TlvView* findTlv(const std::vector<TlvView>& tlvs, uint16_t tag);

// 读取 TLV 值（严格校验长度）
bool readU8(const TlvView& tlv, uint8_t& out);
bool readU16(const TlvView& tlv, uint16_t& out);
bool readU32(const TlvView& tlv, uint32_t& out);
bool readU64(const TlvView& tlv, uint64_t& out);
bool readI32(const TlvView& tlv, int32_t& out);
bool readString(const TlvView& tlv, std::string& out);

// TLV 构造器：按添加顺序拼接 TLV 序列。
class TlvBuilder {
public:
    TlvBuilder();
    explicit TlvBuilder(const std::vector<uint8_t>& init);

    void clear();
    bool empty() const;
    const std::vector<uint8_t>& bytes() const;

    void addU8(uint16_t tag, uint8_t value);
    void addU16(uint16_t tag, uint16_t value);
    void addU32(uint16_t tag, uint32_t value);
    void addU64(uint16_t tag, uint64_t value);
    void addI32(uint16_t tag, int32_t value);
    void addString(uint16_t tag, const std::string& value);
    void addRaw(uint16_t tag, const uint8_t* data, size_t length);
    void addContainer(uint16_t tag, const TlvBuilder& child);
    void addContainer(uint16_t tag, const std::vector<uint8_t>& childBytes);

private:
    std::vector<uint8_t> m_bytes;
};

} // namespace lcsp

#endif // LCSP_TLV_H
