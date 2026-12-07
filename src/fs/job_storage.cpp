#include "parallelvision/storage.hpp"
#include "sha256.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <exception>
#include <functional>
#include <limits>

namespace pv::storage {
namespace {
using oslab::fs::ErrorCode;
using oslab::fs::FsError;
using json = nlohmann::json;
constexpr std::size_t tile_header = 160;
constexpr std::uint64_t input_limit = 64ULL * 1024 * 1024;

[[noreturn]] void bad(const std::string& message) { throw FsError(ErrorCode::corrupt, message); }
std::string sha(const std::uint8_t* bytes, std::size_t size) {
    oslab::fs::detail::Sha256 digest; digest.update(bytes, size); return digest.finish();
}
std::string sha(const Bytes& bytes) { return sha(bytes.data(), bytes.size()); }
std::array<std::uint8_t,32> digest_bytes(const std::string& hex) {
    std::array<std::uint8_t,32> out{};
    const auto nibble = [](char c) { return c <= '9' ? c-'0' : c-'a'+10; };
    for (std::size_t i=0; i<out.size(); ++i)
        out[i] = static_cast<std::uint8_t>((nibble(hex[2*i])<<4) | nibble(hex[2*i+1]));
    return out;
}
bool valid_digest(const std::string& value) {
    return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos;
}
std::uint32_t get32(const std::uint8_t* p) {
    return std::uint32_t(p[0]) | (std::uint32_t(p[1])<<8) | (std::uint32_t(p[2])<<16) | (std::uint32_t(p[3])<<24);
}
std::uint64_t get64(const std::uint8_t* p) { return get32(p) | (std::uint64_t(get32(p+4))<<32); }
void put32(std::uint8_t* p, std::uint32_t v) { for(unsigned i=0;i<4;++i) p[i]=static_cast<std::uint8_t>(v>>(8*i)); }
void put64(std::uint8_t* p, std::uint64_t v) {
    put32(p,static_cast<std::uint32_t>(v)); put32(p+4,static_cast<std::uint32_t>(v>>32));
}
std::uint64_t id_value(const json& value) {
    if (!value.is_string()) bad("IDs must be decimal strings");
    const auto s = value.get<std::string>();
    std::uint64_t id=0;
    const auto parsed=std::from_chars(s.data(),s.data()+s.size(),id);
    if (s.empty() || s[0]=='0' || parsed.ec!=std::errc{} || parsed.ptr!=s.data()+s.size() || !id)
        bad("invalid nonzero canonical uint64 ID");
    return id;
}
std::uint64_t integer(const json& value, std::uint64_t maximum) {
    if (!value.is_number_integer() ||
        (!value.is_number_unsigned() && value.get<std::int64_t>() < 0)) bad("expected nonnegative integer");
    const auto n=value.get<std::uint64_t>();
    if(n>maximum) bad("integer outside permitted range");
    return n;
}
const char* op_name(Operation op) {
    switch(op) { case Operation::gray:return "gray"; case Operation::invert:return "invert"; case Operation::blur:return "blur"; }
    throw FsError(ErrorCode::invalid_argument,"unknown operation");
}
bool same_rect(const TileRect& a,const TileRect& b) {
    return a.x==b.x && a.y==b.y && a.width==b.width && a.height==b.height;
}
Bytes json_bytes(const json& value) { const auto s=value.dump(2); return Bytes(s.begin(),s.end()); }
json parse(const Bytes& bytes) { return json::parse(bytes.begin(),bytes.end()); }
json encode_manifest(const Manifest& m) {
    json tiles=json::array();
    for(std::size_t i=0;i<m.tiles.size();++i) {
        const auto& t=m.tiles[i];
        tiles.push_back({{"tile_id",std::to_string(i+1)}, {"x",t.x},{"y",t.y},{"width",t.width},{"height",t.height}});
    }
    return {{"schema_version",1},{"job_id",std::to_string(m.job_id)},{"owner",m.owner},
        {"operation",op_name(m.operation)},{"priority",m.priority==Priority::high?"high":"normal"},
        {"width",m.width},{"height",m.height},{"tile_count",m.tiles.size()},{"tiles",tiles},
        {"input_path",m.input_path},{"input_encoding","original_encoded"},
        {"input_bytes",m.input_bytes},{"input_sha256",m.input_sha256}};
}
const TileRect& rect_for(const Manifest& m,std::uint64_t tile) {
    if(!tile || tile>m.tiles.size()) throw FsError(ErrorCode::invalid_argument,"tile ID outside manifest");
    return m.tiles[static_cast<std::size_t>(tile-1)];
}
void validate_image(const TileResult& result,const Manifest& m) {
    const auto& r=rect_for(m,result.attempt.tile_id);
    const auto& image=result.image;
    if(!result.attempt.attempt_id || result.pid<=0 || image.width!=r.width || image.height!=r.height ||
       image.channels!=result_channels(m.operation) ||
       image.pixels.size()!=std::size_t(r.width)*static_cast<std::size_t>(r.height)*static_cast<std::size_t>(image.channels))
        throw FsError(ErrorCode::invalid_argument,"invalid tile attempt, PID or pixel shape");
}
Bytes encode_tile(const TileResult& result,const Manifest& m) {
    validate_image(result,m);
    const auto& r=rect_for(m,result.attempt.tile_id);
    Bytes bytes(tile_header+result.image.pixels.size(),0);
    auto* h=bytes.data(); std::memcpy(h,"PVCTILE1",8);
    put32(h+8,1); put32(h+12,static_cast<std::uint32_t>(tile_header));
    put64(h+16,result.attempt.job_id);put64(h+24,result.attempt.tile_id);put64(h+32,result.attempt.attempt_id);
    put32(h+40,static_cast<std::uint32_t>(r.x));put32(h+44,static_cast<std::uint32_t>(r.y));
    put32(h+48,static_cast<std::uint32_t>(r.width));put32(h+52,static_cast<std::uint32_t>(r.height));
    put32(h+56,static_cast<std::uint32_t>(result.image.channels));put32(h+60,static_cast<std::uint32_t>(m.operation));
    put64(h+64,result.image.pixels.size());put32(h+136,static_cast<std::uint32_t>(result.pid));
    const auto payload_hash=digest_bytes(sha(result.image.pixels));
    std::copy(payload_hash.begin(),payload_hash.end(),h+72);
    const auto header_hash=digest_bytes(sha(h,tile_header));
    std::copy(header_hash.begin(),header_hash.end(),h+104);
    std::copy(result.image.pixels.begin(),result.image.pixels.end(),bytes.begin()+tile_header);
    return bytes;
}
StoredTile decode_tile(const Bytes& bytes,const Manifest& m,std::uint64_t tile_id) {
    const auto& rect=rect_for(m,tile_id);
    const auto count=std::size_t(rect.width)*static_cast<std::size_t>(rect.height)*static_cast<std::size_t>(result_channels(m.operation));
    if(bytes.size()!=tile_header+count) bad("tile record length mismatch");
    const auto* h=bytes.data();
    if(std::memcmp(h,"PVCTILE1",8) || get32(h+8)!=1 || get32(h+12)!=tile_header ||
       get64(h+16)!=m.job_id || get64(h+24)!=tile_id || !get64(h+32) ||
       get32(h+40)!=static_cast<std::uint32_t>(rect.x) || get32(h+44)!=static_cast<std::uint32_t>(rect.y) ||
       get32(h+48)!=static_cast<std::uint32_t>(rect.width) || get32(h+52)!=static_cast<std::uint32_t>(rect.height) ||
       get32(h+56)!=static_cast<std::uint32_t>(result_channels(m.operation)) ||
       get32(h+60)!=static_cast<std::uint32_t>(m.operation) || get64(h+64)!=count ||
       get32(h+136)==0 || get32(h+136)>static_cast<std::uint32_t>(std::numeric_limits<pid_t>::max()))
        bad("tile identity/geometry/channel mismatch");
    if(!std::all_of(bytes.begin()+140,bytes.begin()+tile_header,[](auto b){return b==0;})) bad("invalid reserved tile header");
    Bytes header(bytes.begin(),bytes.begin()+tile_header);
    std::fill(header.begin()+104,header.begin()+136,0);
    const auto header_hash=digest_bytes(sha(header));
    const auto payload_hash=digest_bytes(sha(h+tile_header,count));
    if(!std::equal(header_hash.begin(),header_hash.end(),h+104) ||
       !std::equal(payload_hash.begin(),payload_hash.end(),h+72)) bad("tile checksum mismatch");
    return {{{m.job_id,tile_id,get64(h+32)},static_cast<pid_t>(get32(h+136)),
        {rect.width,rect.height,result_channels(m.operation),Bytes(bytes.begin()+tile_header,bytes.end())}},rect};
}
} // namespace

FailureAction failure_action(ErrorCode code) noexcept {
    switch(code) {
        case ErrorCode::no_space:return FailureAction::wait_for_space;
        case ErrorCode::io_error:case ErrorCode::corrupt:case ErrorCode::busy:
        case ErrorCode::closed:case ErrorCode::read_only:return FailureAction::stop_storage;
        default:return FailureAction::fix_request;
    }
}
std::string JobStorage::job_path(std::uint64_t job_id) {
    if(!job_id) throw FsError(ErrorCode::invalid_argument,"job ID must be nonzero");
    return "/jobs/"+std::to_string(job_id);
}
std::string JobStorage::tile_path(std::uint64_t job_id,std::uint64_t tile_id) {
    if(!tile_id) throw FsError(ErrorCode::invalid_argument,"tile ID must be nonzero");
    return job_path(job_id)+"/tiles/"+std::to_string(tile_id)+".bin";
}
JobStorage::JobStorage(oslab::fs::FileSystem& fs):fs_(fs) {
    const auto root=fs_.list("/");
    const auto found=std::find_if(root.begin(),root.end(),[](const auto& e){return e.name=="jobs";});
    if(found==root.end()) fs_.mkdir("/jobs");
    else if(found->type!=oslab::fs::NodeType::directory) bad("/jobs is not a directory");
}
void JobStorage::discard_unsubmitted(std::uint64_t id) {
    const auto root=job_path(id);
    std::function<void(const std::string&)> remove_tree=[&](const std::string& path) {
        for(const auto& entry:fs_.list(path)) {
            const auto child=path+"/"+entry.name;
            if(entry.type==oslab::fs::NodeType::directory) remove_tree(child);
            else fs_.remove(child);
        }
        fs_.remove(path);
    };
    remove_tree(root);
}
Manifest JobStorage::create_job(std::uint64_t id,const std::string& owner,Operation operation,
                                Priority priority,const Bytes& encoded) {
    const auto path=job_path(id);
    if(owner.empty() || owner.size()>128 || owner.find('\0')!=std::string::npos ||
       (priority!=Priority::normal && priority!=Priority::high))
        throw FsError(ErrorCode::invalid_argument,"invalid owner/priority");
    (void)op_name(operation);
    const auto image=decode_image(encoded); // B enforces encoded bytes/dimensions/pixels
    Manifest m{id,owner,operation,priority,image.width,image.height,path+"/input.bin",
               encoded.size(),sha(encoded),split_image(image.width,image.height)};
    const auto bytes=json_bytes(encode_manifest(m));
    fs_.mkdir(path); // if this fails, never clean somebody else's existing job
    try {
        fs_.mkdir(path+"/tiles");
        fs_.write_atomic(m.input_path,encoded); // preserve the exact original encoding
        fs_.write_atomic(path+"/manifest.json",bytes); // publication marker LAST
    } catch(...) {
        const auto error=std::current_exception();
        try { discard_unsubmitted(id); }
        catch(...) { throw FsError(ErrorCode::io_error,"job creation and cleanup failed; do not enqueue"); }
        std::rethrow_exception(error);
    }
    return m;
}
Manifest JobStorage::manifest(std::uint64_t id) {
    const auto bytes=fs_.read(job_path(id)+"/manifest.json");
    try {
        const auto j=parse(bytes);
        if(integer(j.at("schema_version"),1)!=1 || id_value(j.at("job_id"))!=id) bad("unsupported/wrong manifest version or ID");
        const auto op=j.at("operation").get<std::string>();
        Operation operation;
        if(op=="gray") operation=Operation::gray;else if(op=="invert") operation=Operation::invert;
        else if(op=="blur") operation=Operation::blur;else bad("invalid manifest operation");
        const auto priority=j.at("priority").get<std::string>();
        if(priority!="normal" && priority!="high") bad("invalid manifest priority");
        const auto width=static_cast<int>(integer(j.at("width"),max_image_side));
        const auto height=static_cast<int>(integer(j.at("height"),max_image_side));
        Manifest m{id,j.at("owner").get<std::string>(),operation,priority=="high"?Priority::high:Priority::normal,
            width,height,j.at("input_path").get<std::string>(),integer(j.at("input_bytes"),input_limit),
            j.at("input_sha256").get<std::string>(),split_image(width,height)};
        if(m.owner.empty() || m.owner.size()>128 || m.owner.find('\0')!=std::string::npos || !m.input_bytes ||
           m.input_path!=job_path(id)+"/input.bin" || j.at("input_encoding")!="original_encoded" || !valid_digest(m.input_sha256) ||
           integer(j.at("tile_count"),m.tiles.size())!=m.tiles.size() ||
           !j.at("tiles").is_array() || j.at("tiles").size()!=m.tiles.size()) bad("invalid manifest metadata");
        for(std::size_t i=0;i<m.tiles.size();++i) {
            const auto& t=j.at("tiles")[i];
            const TileRect r{static_cast<int>(integer(t.at("x"),max_image_side)),static_cast<int>(integer(t.at("y"),max_image_side)),
                static_cast<int>(integer(t.at("width"),tile_side)),static_cast<int>(integer(t.at("height"),tile_side))};
            if(id_value(t.at("tile_id"))!=i+1 || !same_rect(r,m.tiles[i])) bad("manifest tile order/rect mismatch");
        }
        return m;
    } catch(const FsError&){throw;} catch(const std::exception& e){bad(std::string("invalid manifest: ")+e.what());}
}
Image JobStorage::read_source(std::uint64_t id) {
    const auto m=manifest(id); const auto bytes=fs_.read(m.input_path);
    if(bytes.size()!=m.input_bytes || sha(bytes)!=m.input_sha256) bad("original input length/hash mismatch");
    const auto image=decode_image(bytes);
    if(image.width!=m.width || image.height!=m.height) bad("input dimensions differ from manifest");
    return image;
}
void JobStorage::store_tile(const TileResult& result) {
    const auto m=manifest(result.attempt.job_id);
    const auto bytes=encode_tile(result,m);
    const auto path=tile_path(m.job_id,result.attempt.tile_id);
    try {
        const auto old=fs_.read(path);
        (void)decode_tile(old,m,result.attempt.tile_id);
        if(old!=bytes) throw FsError(ErrorCode::already_exists,"a different committed tile already exists");
        return;
    } catch(const FsError& e) {if(e.code()!=ErrorCode::not_found) throw;}
    fs_.write_atomic(path,bytes);
}
StoredTile JobStorage::read_tile(std::uint64_t id,std::uint64_t tile) {
    const auto m=manifest(id); (void)rect_for(m,tile);
    return decode_tile(fs_.read(tile_path(id,tile)),m,tile);
}
Bytes JobStorage::finalize(std::uint64_t id) {
    const auto entries = fs_.list(job_path(id));
    if (std::any_of(entries.begin(), entries.end(), [](const auto& entry) { return entry.name=="result.json"; }))
        return read_result(id);
    const auto m=manifest(id); std::vector<Image> tiles;
    for(std::size_t i=0;i<m.tiles.size();++i)
        tiles.push_back(decode_tile(fs_.read(tile_path(id,i+1)),m,i+1).result.image);
    const auto result=encode_png(assemble_image(m.width,m.height,m.operation,tiles));
    const auto marker=json_bytes({{"schema_version",1},{"job_id",std::to_string(id)},
        {"width",m.width},{"height",m.height},{"operation",op_name(m.operation)},
        {"bytes",result.size()},{"sha256",sha(result)}});
    fs_.write_atomic(job_path(id)+"/result.png",result);
    fs_.write_atomic(job_path(id)+"/result.json",marker);
    return result;
}
Bytes JobStorage::read_result(std::uint64_t id) {
    const auto m=manifest(id);
    const auto bytes=fs_.read(job_path(id)+"/result.png");
    const auto marker=fs_.read(job_path(id)+"/result.json");
    try {
        const auto j=parse(marker);
        if(integer(j.at("schema_version"),1)!=1 || id_value(j.at("job_id"))!=id ||
           integer(j.at("width"),max_image_side)!=static_cast<std::uint64_t>(m.width) ||
           integer(j.at("height"),max_image_side)!=static_cast<std::uint64_t>(m.height) ||
           j.at("operation")!=op_name(m.operation) || integer(j.at("bytes"),oslab::fs::FileSystem::max_file_bytes)!=bytes.size() ||
           j.at("sha256")!=sha(bytes)) bad("final PNG marker mismatch");
    } catch(const FsError&){throw;} catch(const std::exception& e){bad(std::string("invalid final result marker: ")+e.what());}
    return bytes;
}
std::optional<RecoveryJob> JobStorage::inspect_recovery(std::uint64_t id) {
    std::optional<Manifest> saved;
    try { saved = manifest(id); }
    catch (const FsError& e) { if (e.code()==ErrorCode::not_found) return std::nullopt; throw; }
    try { (void)read_source(id); }
    catch (const FsError& e) {
        if (e.code()==ErrorCode::not_found) bad("published manifest has missing input");
        throw;
    }
    RecoveryJob state{std::move(*saved), {}, {}, false};
    for (std::size_t i=0; i<state.manifest.tiles.size(); ++i) {
        const auto tile = static_cast<std::uint64_t>(i+1);
        try {
            state.committed.push_back(decode_tile(fs_.read(tile_path(id,tile)),state.manifest,tile).result.attempt);
        } catch (const FsError& e) {
            if (e.code()!=ErrorCode::not_found) throw;
            state.missing.push_back(tile);
        }
    }
    const auto entries = fs_.list(job_path(id));
    if (std::any_of(entries.begin(),entries.end(),[](const auto& entry){return entry.name=="result.json";})) {
        if (!state.missing.empty()) bad("published result has missing tiles");
        try { (void)read_result(id); }
        catch (const FsError& e) {
            if (e.code()==ErrorCode::not_found) bad("published result has missing PNG");
            throw;
        }
        state.result_ready=true;
    }
    return state;
}
} // namespace pv::storage
