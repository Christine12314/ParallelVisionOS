#include "parallelvision/storage.hpp"
#include "parallelvision/dispatch_loop.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <random>
#include <set>
#include <unistd.h>

using namespace pv;
using namespace pv::storage;
using namespace std::chrono_literals;
using oslab::fs::FileSystem;
using oslab::fs::FsError;
using oslab::fs::ErrorCode;
namespace {
void check(bool ok,const std::string& message) { if(!ok) throw std::runtime_error(message); }
template<class Fn> void expect(ErrorCode code,Fn action) {
    try{action();}catch(const FsError& e){check(e.code()==code,e.what());return;}
    throw std::runtime_error(std::string("missing expected error: ")+oslab::fs::error_name(code));
}
Image source_image(int width=513,int height=257) {
    Image image{width,height,3,Bytes(std::size_t(width)*static_cast<std::size_t>(height)*3)};
    std::mt19937 random(42);
    for(auto& value:image.pixels) value=static_cast<std::uint8_t>(random());
    return image;
}
struct Fixture {
    std::filesystem::path folder,image;
    explicit Fixture(std::uint64_t capacity=16ULL*1024*1024) {
        auto pattern=(std::filesystem::temp_directory_path()/"pv-abc-XXXXXX").string();
        auto* result=mkdtemp(pattern.data());
        if(!result) throw std::runtime_error("mkdtemp failed");
        folder=result;image=folder/"disk.img";
        FileSystem::format(image.string(),{capacity,capacity<=512*1024?64U:512U});
    }
    ~Fixture(){std::error_code ignored;std::filesystem::remove_all(folder,ignored);}
};
void store_reference(JobStorage& storage,const Manifest& m,const Image& source) {
    const auto whole=serial_image(source,m.operation);
    for(std::size_t i=0;i<m.tiles.size();++i) {
        const auto& r=m.tiles[i];
        Image tile{r.width,r.height,whole.channels,{}};
        for(int y=0;y<r.height;++y) {
            const auto start=(std::size_t(r.y+y)*static_cast<std::size_t>(whole.width)+static_cast<std::size_t>(r.x))*static_cast<std::size_t>(whole.channels);
            tile.pixels.insert(tile.pixels.end(),whole.pixels.begin()+static_cast<std::ptrdiff_t>(start),
                whole.pixels.begin()+static_cast<std::ptrdiff_t>(start+std::size_t(r.width)*static_cast<std::size_t>(whole.channels)));
        }
        storage.store_tile({{m.job_id,i+1,1},getpid(),std::move(tile)});
    }
}
void real_pipeline(const std::filesystem::path& worker,Policy policy) {
    Fixture f; const auto original=source_image(); const auto encoded=encode_png(original);
    std::map<std::uint64_t,Bytes> expected;
    {
        FileSystem fs(f.image.string());JobStorage storage(fs);
        DispatchLoop loop(worker,policy,80ms);auto& scheduler=loop.scheduler();
        std::map<std::uint64_t,Image> sources;
        std::uint64_t id=100;
        for(const auto operation:{Operation::blur,Operation::gray,Operation::invert}) {
            ++id; const auto owner=id==102?"user2":"user1";
            const auto priority=id==102?Priority::high:Priority::normal;
            const auto m=storage.create_job(id,owner,operation,priority,encoded);
            check(m.owner==owner && m.tiles.size()==6,"wrong manifest owner/tiles");
            sources.emplace(id,storage.read_source(id));
            check(sources.at(id).pixels==original.pixels,"original changed in storage");
            scheduler.submit(id,m.priority,m.operation,m.width,m.height,Clock::now());
            expected[id]=encode_png(serial_image(original,operation));
        }
        auto source=[&](std::uint64_t job)->const Image&{return sources.at(job);};
        unsigned exits=0; std::optional<Attempt> failed_attempt;
        auto result=[&](TileResult&& value) {
            check(scheduler.begin_commit(value),"A rejected current result");
            check(!scheduler.begin_commit(value),"A accepted duplicate result");
            const auto before=scheduler.jobs().at(value.attempt.job_id).committed;
            storage.store_tile(value);
            check(scheduler.jobs().at(value.attempt.job_id).committed==before,"storage prematurely changed A's count");
            const auto saved=storage.read_tile(value.attempt.job_id,value.attempt.tile_id);
            check(saved.result.image.pixels==value.image.pixels && saved.result.attempt==value.attempt,"persisted tile mismatch");
            storage.store_tile(value); // identical record is idempotent
            check(scheduler.committed(value.attempt,Clock::now()),"A commit transition failed");
            check(!scheduler.committed(value.attempt,Clock::now()),"duplicate completion counted");
        };
        auto exit=[&](const WorkerExit& event) {
            check(event.assignment.has_value(),"missing failed assignment");
            failed_attempt=event.assignment;++exits;
            check(scheduler.retry(*event.assignment,event.pid,Clock::now(),"terminated"),"A retry failed");
            loop.spawn_worker();
        };
        loop.step(0ms,source,result,exit);
        std::set<pid_t> busy;
        for(const auto& state:loop.workers()) if(state.assignment) busy.insert(state.pid);
        check(busy.size()==4,"expected four real busy workers");
        check(loop.terminate_worker(*busy.begin()),"could not terminate busy worker");
        const auto deadline=Clock::now()+15s;
        auto done=[&]{return std::all_of(scheduler.jobs().begin(),scheduler.jobs().end(),[](const auto& entry){return entry.second.committed==entry.second.tiles.size();});};
        while(!done() && Clock::now()<deadline) loop.step(20ms,source,result,exit);
        check(done() && exits==1 && failed_attempt.has_value(),"pipeline timeout or missing failure recovery");
        const auto& retried=scheduler.jobs().at(failed_attempt->job_id).tiles.at(failed_attempt->tile_id-1);
        check(retried.attempt==failed_attempt->attempt_id+1,"retry attempt did not increase");
        for(const auto& entry:expected) {
            check(storage.finalize(entry.first)==entry.second,"persisted PNG differs from B serial reference");
            check(storage.read_result(entry.first)==entry.second,"download bytes mismatch");
        }
        check(fs.check().ok(),"filesystem inconsistent after A/B/C run");fs.close();
    }
    FileSystem reopened(f.image.string(),{64,true});JobStorage restored(reopened);
    for(const auto& entry:expected) check(restored.read_result(entry.first)==entry.second,"result lost on normal remount");
    std::cout<<"policy="<<(policy==Policy::priority?"priority":policy==Policy::fcfs?"fcfs":"sjf")
             <<" jobs=3 tiles=18 peak_busy=4 killed=1 pixel_difference=0 remount=OK\n";
}
void record_validation() {
    Fixture f;FileSystem fs(f.image.string());JobStorage storage(fs);
    const auto source=source_image();
    const auto m=storage.create_job(1,"user1",Operation::invert,Priority::normal,encode_png(source));
    const auto pending=storage.inspect_recovery(1);
    check(pending && pending->committed.empty() && pending->missing.size()==6 && !pending->result_ready,
          "unprocessed tiles must all be missing");
    fs.mkdir("/jobs/2");
    check(!storage.inspect_recovery(2), "unpublished job should not be resumed");
    check(m.input_path=="/jobs/1/input.bin","wrong original path");
    auto manifest_bytes=fs.read("/jobs/1/manifest.json");
    const auto json=nlohmann::json::parse(manifest_bytes);
    check(json["tiles"][0]["tile_id"]=="1" && json["schema_version"]==1,"manifest schema not aligned");
    expect(ErrorCode::not_found,[&]{storage.finalize(1);});
    store_reference(storage,m,source);
    const auto first=storage.read_tile(1,1);
    auto changed=first.result;changed.image.pixels[0]^=1;
    expect(ErrorCode::already_exists,[&]{storage.store_tile(changed);});
    const auto raw1=fs.read(JobStorage::tile_path(1,1));
    const auto raw2=fs.read(JobStorage::tile_path(1,2));
    fs.write_atomic(JobStorage::tile_path(1,2),raw1); // equal shape, wrong identity
    expect(ErrorCode::corrupt,[&]{storage.read_tile(1,2);});
    expect(ErrorCode::corrupt,[&]{storage.finalize(1);});
    fs.write_atomic(JobStorage::tile_path(1,2),raw2);
    auto damaged=raw1;damaged.back()^=1;fs.write_atomic(JobStorage::tile_path(1,1),damaged);
    expect(ErrorCode::corrupt,[&]{storage.read_tile(1,1);});
    fs.write_atomic(JobStorage::tile_path(1,1),raw1);
    damaged=raw1;damaged[32]^=1;fs.write_atomic(JobStorage::tile_path(1,1),damaged);
    expect(ErrorCode::corrupt,[&]{storage.read_tile(1,1);});
    fs.write_atomic(JobStorage::tile_path(1,1),raw1);
    auto bad_manifest=json;bad_manifest["tiles"][0]["tile_id"]="0";
    const auto bad_string=bad_manifest.dump();fs.write_atomic("/jobs/1/manifest.json",Bytes(bad_string.begin(),bad_string.end()));
    expect(ErrorCode::corrupt,[&]{storage.manifest(1);});
    fs.write_atomic("/jobs/1/manifest.json",manifest_bytes);
    const auto png=storage.finalize(1);auto wrong=png;wrong.back()^=1;
    fs.remove("/jobs/1/result.json");
    const auto incomplete=storage.inspect_recovery(1);
    check(incomplete && incomplete->committed.size()==6 && incomplete->missing.empty() &&
          !incomplete->result_ready, "PNG without completion marker must require finalization only");
    expect(ErrorCode::not_found,[&]{storage.read_result(1);});
    check(storage.finalize(1)==png && storage.read_result(1)==png,
          "finalization did not republish the missing completion marker");
    const auto completed=storage.inspect_recovery(1);
    check(completed && completed->committed.size()==6 && completed->missing.empty() && completed->result_ready,
          "recovery scan missed a completed job");
    fs.write_atomic("/jobs/1/result.png",wrong);
    expect(ErrorCode::corrupt,[&]{storage.read_result(1);});
    expect(ErrorCode::corrupt,[&]{storage.inspect_recovery(1);});
    fs.write_atomic("/jobs/1/result.png",png);
    check(fs.check().ok(),"structure damaged during record validation");
    std::cout<<"manifest, 1-based IDs, same-size tile swaps, header/pixel hashes, duplicate protection: OK\n";
}
void no_space_paths() {
    const auto image=source_image(256,256);const auto encoded=encode_png(image);
    {
        Fixture f(256*1024);FileSystem fs(f.image.string());JobStorage storage(fs);
        const auto before=fs.stats();Scheduler scheduler;
        expect(ErrorCode::no_space,[&]{storage.create_job(1,"user1",Operation::invert,Priority::normal,encode_png(source_image(512,512)));});
        check(fs.list("/jobs").empty() && scheduler.jobs().empty(),"failed upload was published");
        check(fs.stats().free_inodes==before.free_inodes && fs.stats().free_data_blocks==before.free_data_blocks,"upload cleanup leaked resources");
        const auto m=storage.create_job(1,"user1",Operation::invert,Priority::normal,encoded);
        scheduler.submit(1,m.priority,m.operation,m.width,m.height,Clock::now());
        const auto attempt=*scheduler.next(Clock::now());
        scheduler.dispatched(attempt,getpid(),Clock::now(),Clock::now());
        const TileResult result{attempt,getpid(),serial_image(image,Operation::invert)};
        check(scheduler.begin_commit(result),"cannot begin no-space test commit");
        expect(ErrorCode::no_space,[&]{storage.store_tile(result);});
        check(scheduler.jobs().at(1).committed==0,"disk full counted as completion");
        expect(ErrorCode::not_found,[&]{storage.read_tile(1,1);});
        check(failure_action(ErrorCode::no_space)==FailureAction::wait_for_space,"wrong disk-full action");
        check(failure_action(ErrorCode::io_error)==FailureAction::stop_storage,"unsafe I/O retry classification");
        check(fs.check().ok(),"no-space commit damaged structure");
    }
    {
        Fixture f(512*1024);FileSystem fs(f.image.string());JobStorage storage(fs);
        const auto m=storage.create_job(1,"user1",Operation::invert,Priority::normal,encoded);
        store_reference(storage,m,image);
        expect(ErrorCode::no_space,[&]{storage.finalize(1);});
        check(storage.read_tile(1,1).result.image.pixels==serial_image(image,Operation::invert).pixels,"failed PNG save lost committed tile");
        expect(ErrorCode::not_found,[&]{storage.read_result(1);});
        check(fs.check().ok(),"failed final PNG write damaged structure");
    }
    std::cout<<"failed upload cleanup, no false commit, final PNG failure preserves tiles: OK\n";
}
void prepare_backup(const std::filesystem::path& image) {
    FileSystem::format(image.string(),{8*1024*1024,256});FileSystem fs(image.string());JobStorage storage(fs);
    const auto source=source_image();const auto m=storage.create_job(1,"user1",Operation::blur,Priority::high,encode_png(source));
    store_reference(storage,m,source);storage.finalize(1);check(fs.check().ok(),"prepared image invalid");fs.close();
}
void verify_backup(const std::filesystem::path& image) {
    FileSystem fs(image.string(),{64,true});JobStorage storage(fs);const auto source=source_image();
    check(storage.read_source(1).pixels==source.pixels,"restored input mismatch");
    check(storage.read_result(1)==encode_png(serial_image(source,Operation::blur)),"restored PNG mismatch");
    for(std::uint64_t i=1;i<=6;++i) (void)storage.read_tile(1,i);
    check(fs.check().ok(),"restored allocation structure invalid");
}
} // namespace
int main(int argc,char** argv) {
    try {
        if(argc==3 && std::string(argv[1])=="--prepare") {prepare_backup(argv[2]);return 0;}
        if(argc==3 && std::string(argv[1])=="--verify") {verify_backup(argv[2]);return 0;}
        check(argc==2,"usage: pv_storage_tests WORKER or --prepare/--verify IMAGE");
        for(const auto policy:{Policy::priority,Policy::fcfs,Policy::sjf}) real_pipeline(argv[1],policy);
        record_validation();no_space_paths();
        std::cout<<"A/B real sources + C storage integration: PASS\n";return 0;
    } catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
