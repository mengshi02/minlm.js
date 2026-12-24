#include "app.h"
#include "httplib.h"
#include "quickjs.h"

#include <filesystem>
#include <string>
#include <atomic>
#include <cmath>
#include <limits>
#include <thread>
#include <map>
#include <chrono>
#ifndef _WIN32
#include <fnmatch.h>
#endif
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <shared_mutex>
#include <condition_variable>
#include <deque>
#include <random>
#include <sstream>
#include <unordered_map>
#ifdef _WIN32
#include <process.h>
#include <io.h>
#include <fcntl.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/utsname.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#endif

namespace fs = std::filesystem;
namespace minlm { int cli(int, char**); }

struct Project {fs::path root,store;};

#ifndef _WIN32
namespace changes {
constexpr size_t limit=1u<<20;
struct File {
    bool present=false;
    unsigned mode=0600;
    std::string data;
    bool operator==(const File&)const=default;
};
struct Change {
    std::string key;
    fs::path path;
    File before,after;
};
} // namespace changes
#endif

namespace explorer {
constexpr size_t limit=1024*1024;
} // namespace explorer

// One append-only log per thread. Never interpret a client ID as a path.
namespace history {
static thread_local fs::path dir;
static bool valid(const std::string &id){
    return !id.empty() && id.size()<=128 &&
        id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")==std::string::npos;
}
static fs::path init(const char *profile,const fs::path &root){
    const char *home=std::getenv("MINLM_HOME");
    fs::path base;
    if(home && *home) base=home;
    else {
#ifdef _WIN32
        home=std::getenv("USERPROFILE");
#else
        home=std::getenv("HOME");
#endif
        if(!home || !*home) throw std::runtime_error("Set MINLM_HOME to a private directory");
        base=fs::path(home)/".minlm";
    }
    uint64_t hash=14695981039346656037ULL;
    for(unsigned char ch:root.generic_string())
        hash=(hash^ch)*1099511628211ULL;
    auto dir=base/"sessions"/(std::to_string(hash)+"-"+profile);
    for(auto &p:{base,base/"sessions",dir}){
        if(fs::is_symlink(p))throw std::runtime_error("Unsafe history directory");
        fs::create_directories(p);
    }
    auto lock=dir/".lock";
#ifndef _WIN32
    if(chmod(dir.c_str(),0700))throw std::runtime_error("Cannot secure history");
    int fd=open(lock.c_str(),O_CREAT|O_RDWR|O_CLOEXEC|O_NOFOLLOW,0600);
    if(fd<0 || flock(fd,LOCK_EX|LOCK_NB))
#else
    int fd=_wsopen(lock.c_str(),_O_CREAT|_O_RDWR|_O_NOINHERIT,_SH_DENYRW,_S_IREAD|_S_IWRITE);
    if(fd<0)
#endif
    {
#ifndef _WIN32
        if(fd>=0)close(fd);
#endif
        throw std::runtime_error("Cannot lock history. Close the other instance or set MINLM_HOME.");
    }
    // Keep each opened project's exclusive lock until process exit.
    return dir;
}
static std::string access(const std::string &id,const std::string *record){
    static std::mutex journalMu;
    std::lock_guard guard(journalMu);
    std::string out;
    if(id.empty() && !record){
        for(auto &entry:fs::directory_iterator(dir)){
            auto name=entry.path().stem().string();
            if(!entry.is_symlink() && entry.is_regular_file() && entry.path().extension()==".jsonl" && valid(name))
                out+=name+"\n";
        }
        return out;
    }
    if(id!=".projects" && id!=".prompts" && !valid(id))throw std::runtime_error("Invalid history ID");
    auto path=dir/(id+".jsonl");
    if(fs::is_symlink(path) || (fs::exists(path) &&
       (!fs::is_regular_file(path) || fs::hard_link_count(path)!=1)))
        throw std::runtime_error("Unsafe history file");
    if(!record){
        if(!fs::exists(path))return {};
        std::ifstream in(path,std::ios::binary);
        in.exceptions(std::ios::badbit|std::ios::failbit);
        out.resize(fs::file_size(path));
        in.read(out.data(),out.size());
        return out;
    }
    if(record->empty()){fs::remove(path);return {};}
    auto line=*record+"\n";
#ifndef _WIN32
    int fd=open(path.c_str(),O_WRONLY|O_CREAT|O_APPEND|O_CLOEXEC|O_NOFOLLOW,0600);
    if(fd<0)throw std::runtime_error("Cannot open history");
    auto n=write(fd,line.data(),line.size());
    bool ok=n>=0 && size_t(n)==line.size() && fsync(fd)==0;
    if(close(fd))ok=false;
#else
    std::ofstream file(path,std::ios::app|std::ios::binary);
    file<<line;
    file.close();
    bool ok=bool(file);
#endif
    if(!ok)throw std::runtime_error("Cannot save history");
    return {};
}
}

static std::string systemInfo(){
#ifdef _WIN32
    return "Windows";
#else
    struct utsname host{};
    uname(&host);
#ifdef __APPLE__
    char version[128]{};
    size_t len=sizeof version;
    std::string name="macOS";
    if(sysctlbyname("kern.osproductversion",version,&len,nullptr,0)==0)
        name+=" "+std::string(version);
#else
    std::string name=host.sysname;
    std::ifstream info("/etc/os-release");
    for(std::string line;std::getline(info,line);)
        if(line.starts_with("PRETTY_NAME=")){
            name=line.substr(12);
            if(name.size()>1 && name.front()=='"' && name.back()=='"')name=name.substr(1,name.size()-2);
            break;
        }
#endif
    return name+" ("+host.machine+")";
#endif
}

// Hardware values come from the host. Leave unavailable fields empty.
static JSValue hardwareInfo(JSContext *c){
    auto info=JS_NewObject(c);
    auto put=[&](const char *key,const std::string &value){
        if(!value.empty())JS_SetPropertyStr(c,info,key,JS_NewString(c,value.c_str()));
    };
    put("system",systemInfo());
#ifdef __APPLE__
    char chip[256]={};
    size_t size=sizeof chip;
    if(!sysctlbyname("machdep.cpu.brand_string",chip,&size,nullptr,0))
        put("chip",chip);
    uint64_t bytes=0;
    size=sizeof bytes;
    if(!sysctlbyname("hw.memsize",&bytes,&size,nullptr,0))
        put("memory",std::to_string(bytes>>30)+" GiB");
    int cores=0;
    size=sizeof cores;
    if(!sysctlbyname("hw.physicalcpu",&cores,&size,nullptr,0))
        put("cores",std::to_string(cores)+" cores");
#elif defined(__linux__)
    std::ifstream cpu("/proc/cpuinfo");
    for(std::string line;std::getline(cpu,line);){
        if(!line.starts_with("model name") || line.find(':')==line.npos) continue;
        put("chip",line.substr(line.find(':')+1));
        break;
    }
    std::ifstream memory("/proc/meminfo");
    std::string key;
    uint64_t kib;
    if(memory>>key>>kib && key=="MemTotal:")put("memory",std::to_string(kib>>20)+" GiB");
#elif defined(_WIN32)
    MEMORYSTATUSEX memory{};
    memory.dwLength=sizeof memory;
    if(GlobalMemoryStatusEx(&memory))put("memory",std::to_string(memory.ullTotalPhys>>30)+" GiB");
    if(auto chip=std::getenv("PROCESSOR_IDENTIFIER"))put("chip",chip);
#endif
    return info;
}

// QuickJS contexts are per request. Keep a bounded context bridge per UI thread.
// Only the serialized HTTP turn owner touches this cache.
static std::mutex summaryMu;
static std::unordered_map<std::string,std::string> summaries;

static FILE *toEngine, *fromEngine;
static bool tools,agent,vision;
static int outputLimit=2048, contextLimit=2048;
static std::string model,uiLanguage;
static thread_local httplib::DataSink *stream;
static thread_local std::string activeId;
static thread_local std::atomic<bool> cancelled{false};
static std::mutex lifecycle;
struct Turn {
    std::string id,session,prefix;
    std::atomic<bool> *stop;
    int32_t inference=0;
    bool ack=false;
    std::deque<std::string> events;
    std::condition_variable ready;
};
static thread_local Turn *current=nullptr;
static std::map<std::string,Turn*> turns;
static uint64_t sequence=0;
static std::thread reader;
static std::atomic<bool> offline{true};
#ifndef _WIN32
static volatile sig_atomic_t exitRequested=0;
static void requestExit(int){exitRequested=1;}
#endif
#ifdef _WIN32
static HANDLE engineHandle=nullptr;
#else
static std::atomic<pid_t> enginePid{-1};
#endif
static void launch(int argc, char **argv) {
    std::vector<char*> args(argv, argv+argc);
    char mode[]="--stdio";
    args.insert(args.end(), {mode,nullptr});
    int in[2],out[2];
#ifdef _WIN32
    if (_pipe(in,65536,_O_BINARY|_O_NOINHERIT)||_pipe(out,65536,_O_BINARY|_O_NOINHERIT))
        throw std::runtime_error("pipe failed");
    int savedIn=_dup(0), savedOut=_dup(1);
    _dup2(in[0],0); _dup2(out[1],1);
    std::vector<std::string> quoted;
    for(int i=0;i<=argc;i++) quoted.push_back("\""+std::string(args[i])+"\"");
    for(int i=0;i<=argc;i++) args[i]=quoted[i].data();
    auto child=_spawnvp(_P_NOWAIT,argv[0],args.data());
    _dup2(savedIn,0); _dup2(savedOut,1);
    _close(savedIn); _close(savedOut); _close(in[0]); _close(out[1]);
    if(child==-1) throw std::runtime_error("spawn failed");
    engineHandle=(HANDLE)child;
    toEngine=_fdopen(in[1],"wb"); fromEngine=_fdopen(out[0],"rb");
#else
    if(pipe(in)||pipe(out)) throw std::runtime_error("pipe failed");
    int limit=getdtablesize();
    auto child=fork();
    if(child<0) throw std::runtime_error("fork failed");
    if(!child){
        dup2(in[0],0); dup2(out[1],1);
        for(int fd=3;fd<limit;fd++) close(fd);
        execvp(argv[0],args.data());
        _exit(127);
    }
    enginePid=child;
    signal(SIGPIPE,SIG_IGN);
    close(in[0]); close(out[1]);
    toEngine=fdopen(in[1],"w"); fromEngine=fdopen(out[0],"r");
#endif
}
// Only recover the child after a transport or runtime failure.
static void interruptEngine(){
#ifdef _WIN32
    if(engineHandle) TerminateProcess(engineHandle,1);
#else
    if(auto pid=enginePid.load();pid>0) kill(pid,SIGKILL);
#endif
}
static void reapEngine(){
    fclose(toEngine); fclose(fromEngine);
    toEngine=fromEngine=nullptr;
#ifdef _WIN32
    WaitForSingleObject(engineHandle,INFINITE);
    CloseHandle(engineHandle); engineHandle=nullptr;
#else
    while(waitpid(enginePid,nullptr,0)<0 && errno==EINTR){}
    enginePid=-1;
#endif
}
static std::string receive(){
    std::string s;
    for(int c;(c=fgetc(fromEngine))!=EOF;){
        if(c=='\n') return s;
        s+=char(c);
    }
    throw std::runtime_error("Engine disconnected");
}
// One reader owns stdout. The engine echoes our "<turn>:<local id>" string.
static void dispatch(){
    try{
        for(;;){
            auto line=receive();
            constexpr std::string_view start=R"({"id":")";
            if(!line.starts_with(start))throw std::runtime_error("Missing engine response ID");
            auto end=line.find('"',start.size());
            auto sep=line.find(':',start.size());
            if(sep>=end||end==std::string::npos)throw std::runtime_error("Invalid engine response ID");
            auto prefix=line.substr(start.size(),sep-start.size());
            auto local=line.substr(sep+1,end-sep-1);
            line.replace(start.size()-1,end-start.size()+2,local=="stop"?"\"stop\"":local);
            std::lock_guard guard(lifecycle);
            if(auto it=turns.find(prefix);it!=turns.end()){
                it->second->events.push_back(std::move(line));
                it->second->ready.notify_one();
            }
        }
    }catch(...){
        std::lock_guard guard(lifecycle);
        offline=true;
        for(auto &[_,t]:turns)t->ready.notify_one();
    }
}
static std::string nextEvent(){
    std::unique_lock lock(lifecycle);
    current->ready.wait(lock,[]{return offline||!current->events.empty();});
    if(current->events.empty())throw std::runtime_error("Engine disconnected");
    auto line=std::move(current->events.front());
    current->events.pop_front();
    return line;
}
// Each request keeps its selected project. The server and model retain their
// original cwd, including for relative model paths and engine relaunches.
static const fs::path startup=fs::canonical(fs::current_path());
static thread_local fs::path projectRoot=startup;
static thread_local std::string projectId;
static std::unordered_map<std::string,Project> projects;
static std::string openProject(const fs::path &root){
    for(auto &[id,p]:projects)if(p.root==root)return id;
    auto id=std::to_string(projects.size());
    auto store=fs::canonical(history::init(agent?"agent-v09-loop":tools?"read-v09-loop":"chat-v09-loop",root));
    projects.emplace(id,Project{root,store});
    return id;
}
static bool selectProject(std::string id){
    if(id.empty())id="0";
    auto it=projects.find(id);
    if(it==projects.end())return false;
    auto &p=it->second;
    std::error_code ec;
    if(!fs::is_directory(p.root,ec) || fs::canonical(p.root,ec)!=p.root)return false;
    projectId=id;
    projectRoot=p.root;
    history::dir=p.store;
    return true;
}
static fs::path workspacePath(const std::string &name,bool resolvedPath=false){
    fs::path p(name);
    if(!tools) throw std::runtime_error("Workspace tools are disabled");
    // Absolute paths here must already have been resolved by resolvePath.
    if(resolvedPath && p.is_absolute()){
        if(fs::weakly_canonical(p)!=p || fs::is_symlink(p))
            throw std::runtime_error("Target path changed. Check it again.");
        return p;
    }
    if(p.has_root_path()) throw std::runtime_error("Target outside workspace: "+projectRoot.string()+". Use a project-relative path.");
    fs::path target=projectRoot;
    for(const auto &part:p){
        if(part==".") continue;
        if(part==".." || part.string().starts_with(".") || part=="node_modules")
            throw std::runtime_error("Parent directories, hidden directories and node_modules are excluded");
        target/=part;
        if(fs::is_symlink(target)) throw std::runtime_error("Cannot access files via symlinks");
    }
    return target;
}

// Text pages use byte cursors on UTF-8 boundaries. Never re-run commands to page their output.
static std::string pageText(const std::string &s,size_t offset,size_t limit,size_t base=0){
    if(offset<base)offset=base;
    size_t i=std::min(offset-base,s.size()),j=std::min(i+limit,s.size());
    auto continuation=[&](size_t n){return n<s.size()&&(s[n]&0xc0)==0x80;};
    while(i&&continuation(i))--i;
    while(j>i&&continuation(j))--j;
    auto out=s.substr(i,j-i);
    if(j<s.size())out+="\n[next offset="+std::to_string(base+j)+"]";
    return out;
}
static std::string filesTool(const std::string &op,const std::string &path,const std::string &pattern,
                             size_t offset,size_t limit,size_t first,size_t last){
    const auto root=workspacePath(path,agent);
    if(op=="read"){
        if(!fs::exists(root))return "No such file";
        if(!fs::is_regular_file(root))throw std::runtime_error("Expected a regular file");
        std::ifstream f(root,std::ios::binary);
        if(!f)throw std::runtime_error("Cannot open file");
        if(last&&last<first)throw std::runtime_error("end_line precedes start_line");
        if(offset)f.seekg(offset);
        else for(size_t n=1;n<first&&f&&!cancelled;n++)f.ignore(std::numeric_limits<std::streamsize>::max(),'\n');
        if(!f||f.peek()==EOF)return "";
        size_t base=size_t(f.tellg());
        std::string data;
        char ch;
        for(size_t n=first;data.size()<=limit&&f.get(ch);){
            if(!ch)throw std::runtime_error("Binary file");
            data+=ch;
            if(ch=='\n'&&!offset&&last&&++n>last)break;
        }
        return pageText(data,base,limit,base);
    }
    if(!fs::is_directory(root))throw std::runtime_error("Expected a directory");
    std::string result;
    size_t skipped=0,entries=0;
    bool more=false;
    auto emitLine=[&](std::string line){
        if(skipped++<offset)return true;
        if(!result.empty()&&result.size()+line.size()+1>limit){more=true;return false;}
        result+=line.substr(0,limit)+"\n";
        ++entries;
        return true;
    };
    auto children=[](const fs::path &dir){
        std::vector<fs::path> items;
        for(auto &item:fs::directory_iterator(dir,fs::directory_options::skip_permission_denied)){
            auto n=item.path().filename().string();
            if(cancelled)break;
            if(n.starts_with(".")||n=="node_modules"||item.is_symlink())continue;
            items.push_back(item.path());
        }
        std::sort(items.begin(),items.end());return items;
    };
    std::vector<fs::path> dirs{root};
    while(!dirs.empty()&&!cancelled&&!more){
        auto dir=dirs.back();dirs.pop_back();
        for(auto &p:children(dir)){
            if(cancelled||more)break;
            auto rel=p.lexically_relative(root).generic_string();
            if(op=="list"){
                emitLine(rel+(fs::is_directory(p)?"/":""));
                continue;
            }
            if(fs::is_directory(p)){dirs.push_back(p);continue;}
            if(!fs::is_regular_file(p))continue;
            if(op=="glob"){
#ifndef _WIN32
                auto mask=pattern.starts_with("**/")?pattern.substr(3):pattern;
                auto target=mask.find('/')==std::string::npos?p.filename().string():rel;
                if(!fnmatch(mask.c_str(),target.c_str(),0))emitLine(rel);
#else
                throw std::runtime_error("glob requires POSIX");
#endif
            }else if(op=="search"){
                std::ifstream f(p,std::ios::binary);
                std::string line;
                for(size_t n=1;!cancelled&&std::getline(f,line);++n){
                    if(line.find('\0')!=std::string::npos)break;
                    auto pos=line.find(pattern);
                    if(pos!=std::string::npos&&!emitLine(rel+":"+std::to_string(n)+": "+line.substr(pos>80?pos-80:0,320)))break;
                }
            }
        }
    }
    if(more)result+="[next offset="+std::to_string(offset+entries)+"]";
    return result;
}

#ifndef _WIN32
namespace jobs {
using namespace std::chrono_literals;
struct Job {
    std::string project,log,turn;
    size_t base=0;
    pid_t pid=-1;
    int fd=-1,code=-1;
    bool done=false;
    void append(const char *buf,size_t n){
        log.append(buf,n);
        if(log.size()>1024*1024){
            auto cut=log.size()-900*1024;
            log.erase(0,cut);base+=cut;
        }
    }
    void update(){
        if(done)return;
        char buf[8192];
        for(int i=0;i<64;i++){
            auto n=read(fd,buf,sizeof buf);
            if(n<=0)break;
            append(buf,n);
        }
        int status=0;
        auto ended=waitpid(pid,&status,WNOHANG);
        if(ended==pid||(ended<0&&errno==ECHILD)){
            done=true;
            code=WIFEXITED(status)?WEXITSTATUS(status):128+WTERMSIG(status);
            kill(-pid,SIGKILL);
            for(int i=0;i<64;i++){
                auto n=read(fd,buf,sizeof buf);
                if(n<=0)break;
                append(buf,n);
            }
            close(fd);fd=-1;
        }
    }
    void stop(){
        if(done||pid<=0)return;
        kill(-pid,SIGTERM);
        for(int i=0;i<15&&!done;i++){update();std::this_thread::sleep_for(20ms);}
        if(!done){
            kill(-pid,SIGKILL);
            kill(pid,SIGKILL);
            while(!done){update();if(!done)std::this_thread::sleep_for(10ms);}
        }
    }
    ~Job(){stop();}
};
struct Registry {
    std::mutex mu;
    std::map<int,Job> items;
    int next=1;
    std::atomic<bool> terminate{false};
    std::thread worker;
    ~Registry(){terminate=true;worker.join();}
    Registry():worker([this](){
        while(!terminate){
            {std::lock_guard lock(mu);for(auto &[id,j]:items)j.update();}
            std::this_thread::sleep_for(40ms);
        }
    }){}
    int reserve(){
        if(items.size()>=32){
            auto it=std::find_if(items.begin(),items.end(),[](auto &e){return e.second.done;});
            if(it==items.end())throw std::runtime_error("Stop an existing process first");
            items.erase(it);
        }
        int id=next++;
        items[id].project=projectId;
        return id;
    }
};
static Registry &registry(){static Registry r;return r;}
static void finishTurn(const std::string &id,bool stopped){
    auto &r=registry();
    std::lock_guard lock(r.mu);
    for(auto &[key,j]:r.items){
        if(!id.empty()&&j.turn==id){
            if(stopped)j.stop();
            j.turn.clear();
        }
    }
}
static std::string saveOutput(const std::string &data,size_t base,int code){
    auto &r=registry();std::lock_guard lock(r.mu);
    if(r.items.size()>=32&&std::none_of(r.items.begin(),r.items.end(),[](auto &e){return e.second.done;}))
        return "log storage full; preview only\n";
    auto id=r.reserve();auto &j=r.items[id];
    j.done=true;j.log=data;j.base=base;j.code=code;
    return "log id="+std::to_string(id)+" offset="+std::to_string(base)+"\n";
}
static std::string control(const std::string &op,int id,const std::string &command,int port,size_t offset,size_t limit){
    auto &r=registry();
    std::unique_lock lock(r.mu);
    if(op=="start_process"){
        id=r.reserve();
        auto &j=r.items[id];j.turn=activeId;
        int pipes[2];
        if(pipe(pipes)){r.items.erase(id);throw std::runtime_error("pipe failed");}
        int maxfd=getdtablesize();
        fcntl(pipes[0],F_SETFL,O_NONBLOCK);
        auto pid=fork();
        if(!pid){
            setpgid(0,0);
            signal(SIGPIPE,SIG_DFL);
            int in=open("/dev/null",O_RDONLY);
            if(chdir(projectRoot.c_str())||in<0||dup2(in,0)<0||dup2(pipes[1],1)<0||dup2(pipes[1],2)<0)_exit(126);
            for(int i=3;i<maxfd;i++)close(i);
            execl("/bin/sh","sh","-c",command.c_str(),(char*)nullptr);_exit(127);
        }
        close(pipes[1]);
        if(pid<0){close(pipes[0]);r.items.erase(id);throw std::runtime_error("fork failed");}
        setpgid(pid,pid);j.pid=pid;j.fd=pipes[0];
        lock.unlock();std::this_thread::sleep_for(150ms);lock.lock();
    }
    auto describe=[](int key,const Job &j){
        return "id="+std::to_string(key)+" pid="+std::to_string(j.pid)+(j.done?" exit="+std::to_string(j.code):" running");
    };
    if(!id&&op=="process_status"){
        std::string rows;
        for(auto &[k,j]:r.items)if(j.project==projectId&&j.pid>0)rows+=describe(k,j)+"\n";
        return rows.empty()?"No managed processes":rows;
    }
    if(!r.items.contains(id)||r.items.at(id).project!=projectId)throw std::runtime_error("Unknown project process ID");
    auto &j=r.items.at(id);
    j.update();
    if(op=="stop_process"||(op=="start_process"&&cancelled))j.stop();
    std::string probe;
    if(port&&!j.done&&op=="process_status"){
        if(port>65535)throw std::runtime_error("Invalid port");
        lock.unlock();
        httplib::Client client("127.0.0.1",port);
        client.set_connection_timeout(1,0);client.set_read_timeout(1,0);client.set_write_timeout(1,0);
        int http=0;
        client.Get("/",[&](const httplib::Response &response){http=response.status;return false;},
                   [](const char*,size_t){return false;});
        probe=http?" HTTP "+std::to_string(http):" HTTP not verified";
        lock.lock();j.update();
    }
    const auto begin=offset!=std::numeric_limits<size_t>::max()?offset:j.base+(j.log.size()>limit?j.log.size()-limit:0);
    return describe(id,j)+probe+" log range="+std::to_string(j.base)+".."+std::to_string(j.base+j.log.size())+"\n"+
        pageText(j.log,begin,limit,j.base);
}
}
#endif

// Shell and file snapshots
#ifndef _WIN32
static std::string shell(const std::string &command){
    using namespace std::chrono;
    int fd[2];
    if(pipe(fd)) throw std::runtime_error("pipe failed");
    const char *script=command.c_str();
    int limit=getdtablesize();
    pid_t pid=fork();
    if(!pid){
        if(chdir(projectRoot.c_str()))_exit(126);
        setpgid(0,0);
        int nullfd=open("/dev/null",O_RDONLY);
        if(nullfd<0 || dup2(nullfd,0)<0 || dup2(fd[1],1)<0 || dup2(fd[1],2)<0) _exit(126);
        for(int i=3;i<limit;i++) close(i);
        execl("/bin/sh","sh","-c",script,(char*)nullptr);
        _exit(127);
    }
    close(fd[1]);
    if(pid<0){close(fd[0]);throw std::runtime_error("fork failed");}
    setpgid(pid,pid);
    fcntl(fd[0],F_SETFL,O_NONBLOCK);
    std::string out;
    auto heartbeat=steady_clock::now()+seconds(3);
    int status=0;
    bool exited=false;size_t base=0;
    for(;;){
        char buf[4096];
        auto n=read(fd[0],buf,sizeof buf);
        if(n>0){
            out.append(buf,n);
            if(out.size()>1024*1024){base+=out.size()-900*1024;out.erase(0,out.size()-900*1024);}
        }
        if(!exited) exited=waitpid(pid,&status,WNOHANG)==pid;
        if(exited && n<=0) break;
        if(steady_clock::now()>=heartbeat){
            const std::string msg=R"({"event":"progress","message":"Command running, readiness unverified · Esc to stop"})" "\n";
            if(!stream->write(msg.data(),msg.size()))cancelled=true;
            heartbeat=steady_clock::now()+seconds(3);
        }
        if(cancelled){
            kill(-pid,SIGKILL);
            if(!exited) waitpid(pid,&status,0);
            close(fd[0]);
            return "Stopped";
        }
        if(n<=0) std::this_thread::sleep_for(milliseconds(15));
    }
    close(fd[0]);
    int code=WIFEXITED(status)?WEXITSTATUS(status):128+WTERMSIG(status);
    if(out.size()>640){
        auto info=jobs::saveOutput(out,base,code);
        out=info+out.substr(0,300)+"\n...\n"+out.substr(out.size()-300);
    }
    return "exit "+std::to_string(code)+"\n"+out;
}

// Per-project immutable snapshots. The browser supplies a thread and opaque key only.
namespace changes {
static std::mutex writeMu;
static void require(bool ok,const char *message){
    if(!ok)throw std::runtime_error(message);
}
struct Handle {
    int fd;
    ~Handle(){if(fd>=0)close(fd);}
};
static void writeAll(int fd,const std::string &bytes){
    for(size_t i=0;i<bytes.size();){
        auto n=write(fd,bytes.data()+i,bytes.size()-i);
        if(n<0&&errno==EINTR)continue;
        require(n>0,"Failed to save file");i+=size_t(n);
    }
    require(fsync(fd)==0,"Failed to sync file");
}
static File read(const fs::path &path,size_t max=limit){
    require(path.is_absolute() && fs::weakly_canonical(path)==path && !fs::is_symlink(path),
            "Path changed or contains a symlink");
    Handle h{open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK)};
    if(h.fd<0&&errno==ENOENT)return {};
    struct stat st{};
    require(h.fd>=0 && fstat(h.fd,&st)==0 && S_ISREG(st.st_mode) && st.st_nlink==1,
            "Expected a readable regular file with one link");
    require(size_t(st.st_size)<=max,"File exceeds the undo size limit");
    File f{true,unsigned(st.st_mode&0777),{}};
    char buf[8192];
    for(;;){
        auto n=::read(h.fd,buf,sizeof buf);
        if(n<0&&errno==EINTR)continue;
        require(n>=0&&f.data.size()+size_t(n)<=max,"File changed or could not be read");
        if(!n)break;
        f.data.append(buf,size_t(n));
    }
    require(f.data.size()==size_t(st.st_size),"File changed while reading");
    return f;
}
static fs::path folder(const std::string &thread){
    require(history::valid(thread),"Invalid session ID");
    auto dir=fs::absolute(history::dir)/("changes-"+thread);
    require(!fs::is_symlink(dir)&&fs::canonical(dir.parent_path())==dir.parent_path(),"Snapshot directory changed");
    return dir;
}
static std::string token(){
    std::random_device rand;
    std::string id;
    for(int i=0;i<32;++i)id+="0123456789abcdef"[rand()&15];
    return id;
}
static Change prepare(const std::string &name,bool create,const std::string &from,const std::string &to,bool whole=false){
    auto path=workspacePath(name,true);
    Change x{token(),path,read(path),{}};
    require(whole||x.before.present!=create,"Target already exists or original file is missing");
    x.after=x.before;
    x.after.present=true;
    if(whole||create)x.after.data=to;
    else{
        auto at=x.before.data.find(from);
        require(!from.empty()&&at!=std::string::npos&&x.before.data.find(from,at+1)==std::string::npos,
                "Expected one exact text match");
        x.after.data.replace(at,from.size(),to);
    }
    require(x.before.data.find('\0')==std::string::npos&&x.after.data.find('\0')==std::string::npos,"Text files only");
    require(x.after.data.size()<=limit,"Updated file exceeds 1 MiB");
    require(x.after!=x.before,"No changes");
    return x;
}
// Catch accidental truncation/corruption. This is local private storage, not a signature.
static std::string checksum(const std::string &s){
    uint64_t hash=14695981039346656037ULL;
    for(unsigned char c:s)hash=(hash^c)*1099511628211ULL;
    return std::to_string(hash);
}
static void save(const Change &x,const fs::path &p){
    const auto path=x.path.string();
    auto body=std::to_string(x.before.present)+" "+std::to_string(x.after.mode)+" "+
        std::to_string(path.size())+" "+std::to_string(x.before.data.size())+"\n"+
        path+x.before.data+x.after.data;
    Handle h{open(p.c_str(),O_WRONLY|O_EXCL|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600)};
    require(h.fd>=0,"Cannot create undo snapshot");
    try{writeAll(h.fd,checksum(x.key+body)+"\n"+body);}
    catch(...){unlink(p.c_str());throw;}
}
static Change load(const fs::path &p,const std::string &key){
    const auto bytes=read(p,3*limit).data;
    auto nl=bytes.find('\n');
    require(nl!=std::string::npos&&bytes.substr(0,nl)==checksum(key+bytes.substr(nl+1)),"Corrupt or expired snapshot");
    std::istringstream in(bytes.substr(nl+1));
    Change x; x.key=key;
    size_t pathLen=0,oldLen=0;
    require(bool(in>>x.before.present>>x.before.mode>>pathLen>>oldLen)&&in.get()=='\n'&&
            pathLen>0&&pathLen<65536&&oldLen<=limit&&x.before.mode<=0777,"Invalid snapshot format");
    auto data=bytes.substr(nl+1+size_t(in.tellg()));
    require(data.size()>=pathLen+oldLen&&data.size()-pathLen-oldLen<=limit &&
            data.find('\0')==std::string::npos,"Invalid snapshot length");
    x.path=data.substr(0,pathLen);
    x.before.data=data.substr(pathLen,oldLen);
    x.after={true,x.before.mode,data.substr(pathLen+oldLen)};
    return x;
}
struct Conflict : std::runtime_error {using std::runtime_error::runtime_error;};
static void install(const fs::path &target,const File &expected,const File &desired){
    const char *conflict="File changed, was deleted or replaced. No action taken.";
    if(read(target)!=expected)throw Conflict(conflict);
    if(!desired.present){
        require(unlink(target.c_str())==0,"Cannot undo file creation");
    }else{
        auto tmp=(target.parent_path()/".minlm-XXXXXX").string();
        Handle h{mkstemp(tmp.data())};
        require(h.fd>=0,"Cannot create temporary file");
        try{
            writeAll(h.fd,desired.data);
            require(fchmod(h.fd,desired.mode)==0,"Cannot restore file permissions");
            if(read(target)!=expected)throw Conflict(conflict);
            if(expected.present)require(rename(tmp.c_str(),target.c_str())==0,"Cannot replace file");
            else require(link(tmp.c_str(),target.c_str())==0,"File already exists or could not be created");
        }catch(...){unlink(tmp.c_str());throw;}
        if(!expected.present)unlink(tmp.c_str());
    }
    require(read(target)==desired,"Content verification failed. Check the file on disk.");
}
static void commit(const Change &x,const std::string &thread){
    auto dir=folder(thread);
    if(mkdir(dir.c_str(),0700)!=0)require(errno==EEXIST&&fs::is_directory(dir),"Cannot create undo directory");
    auto snap=dir/(x.key+".applied");
    save(x,snap);
    try{
        require(!cancelled,"Turn stopped");
        install(x.path,x.before,x.after);
    }catch(...){
        // Keep the recovery bytes if the target might already have changed.
        try{if(read(x.path)==x.before)unlink(snap.c_str());}catch(...){}
        throw;
    }
}
static void prop(JSContext *c,JSValue obj,const char *key,const std::string &v){
    JS_SetPropertyStr(c,obj,key,JS_NewStringLen(c,v.data(),v.size()));
}
static JSValue details(JSContext *c,const Change &x){
    JSValue obj=JS_NewObject(c);
    prop(c,obj,"key",x.key);prop(c,obj,"path",x.path.string());
    prop(c,obj,"before",x.before.data);prop(c,obj,"after",x.after.data);
    JS_SetPropertyStr(c,obj,"created",JS_NewBool(c,!x.before.present));
    return obj;
}
static void checkText(JSContext *c,const std::string &bytes){
    auto value=JS_NewStringLen(c,bytes.data(),bytes.size());
    size_t n=0;
    auto p=JS_ToCStringLen(c,&n,value);
    JS_FreeValue(c,value);
    require(p!=nullptr,"Cannot decode file");
    bool valid=n==bytes.size()&&!memcmp(p,bytes.data(),n);
    JS_FreeCString(c,p);
    require(valid,"Diff requires UTF-8 text");
}
static JSValue access(JSContext *c,const std::string &thread,const std::string &key,const std::string &op){
    require(key.size()==32&&key.find_first_not_of("0123456789abcdef")==key.npos,"Invalid change ID");
    auto dir=folder(thread);
    auto applied=dir/(key+".applied"),undone=dir/(key+".undone");
    bool active=fs::exists(applied);
    require(active!=fs::exists(undone),"Snapshot unavailable. Reload the chat.");
    auto src=active?applied:undone,dst=active?undone:applied;
    auto x=load(src,key);
    // Audit only a committed snapshot. Do not return disk content on drift.
    if(op=="verify"){
        require(active,"Change already undone");
        return JS_NewBool(c,read(x.path)==x.after);
    }
    if(op!="view"){
        require(op==(active?"undo":"redo"),"Action already applied. Reload the chat.");
        install(x.path,active?x.after:x.before,active?x.before:x.after);
        require(rename(src.c_str(),dst.c_str())==0,"File changed but snapshot update failed. Check the file on disk.");
        active=!active;
    }
    auto obj=details(c,x);
    JS_SetPropertyStr(c,obj,"applied",JS_NewBool(c,active));
    return obj;
}
}

#endif

// Browser-only, separate from the model's tool registry.
namespace explorer {
using std::string;
static void check(bool ok,const char *why){
    if(!ok)throw std::runtime_error(why);
}
static bool visible(const string &s){
    return !s.empty() && s.front()!='.' && s!="node_modules" &&
           s.find_first_of("/\\\r\n")==string::npos && s.find('\0')==string::npos;
}
static fs::path resolve(const fs::path &base,const string &rel){
    fs::path p(rel);
    check(!p.has_root_path() && rel.size()<4096,"Invalid path");
    auto result=base;
    for(const auto &part:p){
        check(visible(part.string())&&!part.has_root_path(),"Only visible paths inside the project are accessible");
        result/=part;
        check(!fs::is_symlink(result),"Symlinks are unsupported");
    }
    check(fs::weakly_canonical(result)==result,"Path changed");
    return result;
}
static string browse(const fs::path &root,const string &op,const string &arg){
    string out;
    size_t count=0;
    auto visit=[&](const fs::directory_entry &item){
        std::error_code ec;
        auto type=item.symlink_status(ec).type();
        bool dir=type==fs::file_type::directory;
        if(!visible(item.path().filename().string())||(!dir&&type!=fs::file_type::regular))return false;
        auto name=item.path().lexically_relative(root).generic_string();
        if(op=="list"||(!dir&&name.find(arg)!=string::npos)){
            out+=(dir?"d":"f")+name+char(0);
            check(out.size()<=limit,"Too many results. Narrow your search.");
        }
        return true;
    };
    if(op=="search"){
        check(!arg.empty()&&arg.size()<512,"Enter a shorter filename");
        fs::recursive_directory_iterator it(root,fs::directory_options::skip_permission_denied),end;
        for(;it!=end;++it){
            if(++count>50000){out+="!Only the first 50000 entries were searched";break;}
            if(!visit(*it))it.disable_recursion_pending();
        }
        return out;
    }
    auto p=resolve(root,arg);
    if(op=="list"){
        for(auto &entry:fs::directory_iterator(p))visit(entry);
        return out;
    }
    check(op=="read"&&fs::is_regular_file(p)&&fs::hard_link_count(p)==1,"File missing or preview unsupported");
    check(fs::file_size(p)<=limit,"File exceeds 1 MiB");
    std::ifstream file(p,std::ios::binary);
    out.resize(limit+1);
    file.read(out.data(),out.size());
    check(file.eof()&&!file.bad()&&size_t(file.gcount())<=limit,"File unreadable or too large");
    out.resize(file.gcount());
    check(out.find('\0')==string::npos,"Cannot preview binary files");
    return out;
}
#ifndef _WIN32
// Never use a shell. Bound output, execution time and inherited environment.
static string git(const fs::path &root,std::vector<string> args,bool missing=false){
    std::vector<string> cmd={"git","--no-pager","--no-optional-locks","--literal-pathspecs",
        "-c","core.fsmonitor=false","-c","core.hooksPath=/dev/null","-c","color.ui=false",
        "-c","diff.renames=false","-c","core.untrackedCache=false"};
    cmd.insert(cmd.end(),args.begin(),args.end());
    std::vector<char*> argv;
    for(auto &s:cmd)argv.push_back(s.data());
    argv.push_back(nullptr);
    char path[]="PATH=/usr/bin:/bin",config[]="GIT_CONFIG_NOSYSTEM=1",home[]="HOME=/dev/null",
         prompt[]="GIT_TERMINAL_PROMPT=0",lazy[]="GIT_NO_LAZY_FETCH=1",protocol[]="GIT_ALLOW_PROTOCOL=";
    char *env[]={path,config,home,prompt,lazy,protocol,nullptr};
    int fd[2];
    check(pipe(fd)==0,"Cannot create Git pipe");
    auto pid=fork();
    if(!pid){
        setpgid(0,0);
        close(fd[0]);dup2(fd[1],1);close(fd[1]);
        int null=open("/dev/null",O_RDWR);dup2(null,0);dup2(null,2);
        if(chdir(root.c_str()))_exit(126);
        execve("/usr/bin/git",argv.data(),env);_exit(127);
    }
    close(fd[1]);
    if(pid<0){close(fd[0]);throw std::runtime_error("Cannot start Git");}
    setpgid(pid,pid);
    string out;
    auto until=std::chrono::steady_clock::now()+std::chrono::seconds(6);
    bool done=false;
    while(std::chrono::steady_clock::now()<until&&out.size()<=4*limit){
        pollfd p{fd[0],POLLIN,0};
        if(poll(&p,1,100)<=0)continue;
        char buf[16384];
        auto n=read(fd[0],buf,sizeof buf);
        if(n<=0){done=n==0;break;}
        out.append(buf,n);
    }
    close(fd[0]);
    if(!done){kill(-pid,SIGKILL);kill(pid,SIGKILL);}
    int status=0;
    while(waitpid(pid,&status,0)<0&&errno==EINTR){}
    check(done,"Git timed out or output exceeded 4 MiB");
    check(WIFEXITED(status)&&(WEXITSTATUS(status)==0||(missing&&WEXITSTATUS(status)==1)),
          "Git failed. Check /usr/bin/git and repository settings.");
    return out;
}
#endif
static string inspectGit(const fs::path &root,const string &op,const string &arg){
#ifdef _WIN32
    throw std::runtime_error("Git on Windows is unavailable in this build");
#else
    auto meta=root/".git";
    check(!fs::is_symlink(meta)&&(fs::is_directory(meta)||fs::is_regular_file(meta)),"Open the Git repository root");
    check(git(root,{"rev-parse","--show-toplevel"})==root.string()+"\n","Working tree does not match the project");
    check(git(root,{"config","--get-regexp","^filter\\..*\\.(clean|process|smudge)$"},true).empty(),
          "Git preview disabled for repositories with external filters");
    if(op=="status")return git(root,{"status","--porcelain=v1","--branch","--no-renames","-z","-uall","--ignore-submodules=all"});
    check(op=="staged"||op=="unstaged"||op=="stats","Unknown operation");
    std::vector<string> args={"diff","--no-ext-diff","--no-textconv","--no-renames","--ignore-submodules=all"};
    if(op=="stats"){
        args.insert(args.end(),{"--numstat","-z"});
        auto work=git(root,args);
        args.push_back("--cached");
        return work+char(0)+git(root,args);
    }
    check(!arg.empty(),"Select a file");
    resolve(root,arg);
    if(op=="staged")args.push_back("--cached");
    args.insert(args.end(),{"--",arg});
    return git(root,args);
#endif
}
}

// QuickJS host bindings
static std::string inspect(const std::string &name,bool resolved=false,int kind=0){
    auto target=workspacePath(name,resolved);
    std::string data;
    if(fs::is_directory(target)){
        if(kind==1)throw std::runtime_error("Use list for directories");
        for(auto &item:fs::directory_iterator(target)){
            auto n=item.path().filename().string();
            if(!n.starts_with(".") && n!="node_modules" && !item.is_symlink())
                data+=n+(item.is_directory()?"/\n":"\n");
            if(data.size()>1800) break;
        }
    }else if(fs::is_regular_file(target)){
        if(kind==2)throw std::runtime_error("Use read for files");
        std::ifstream f(target,std::ios::binary);
        char b[1801]; f.read(b,sizeof b); data.assign(b,f.gcount());
    }else return "No such file";
    if(data.size()>1800) data=data.substr(0,1800)+"...[truncated]";
    return data;
}
static JSValue native(JSContext *c,JSValueConst,int argc,JSValueConst *args,int op){
    if(cancelled && op>=3 && op<=5) return JS_NULL;
    std::string s;
    if(argc){
        auto p=JS_ToCString(c,args[0]);
        if(!p) return JS_EXCEPTION;
        s=p; JS_FreeCString(c,p);
    }
    try{
        switch(op){
        case 14: {
            std::lock_guard guard(lifecycle);
            auto key=projectId+"/"+s;
            for(auto &[_,t]:turns)if(t!=current&&t->session==key)return JS_FALSE;
            current->session=key;
            return JS_TRUE;
        }
        case 13: {
            if(!tools||argc!=9)throw std::runtime_error("Invalid tool request");
            auto arg=[&](int i){
                auto p=JS_ToCString(c,args[i]);
                if(!p)throw std::runtime_error("Invalid argument");
                std::string v=p;JS_FreeCString(c,p);return v;
            };
            auto number=[&](int i,size_t fallback)->size_t{
                auto v=arg(i);if(v.empty())return fallback;
                if(v.size()>9||v.find_first_not_of("0123456789")!=std::string::npos)
                    throw std::runtime_error("Expected a non-negative integer");
                return std::stoul(v);
            };
            auto limit=std::clamp<size_t>(number(4,900),64,4096);
            if(s=="read"||s=="list"||s=="glob"||s=="search")
                s=filesTool(s,arg(1),arg(2),number(3,0),limit,number(5,1),number(6,0));
#ifndef _WIN32
            else if(agent&&(s=="start_process"||s=="stop_process"||s=="process_status"))
                s=jobs::control(s,number(7,0),arg(2),number(8,0),number(3,std::numeric_limits<size_t>::max()),limit);
#endif
            else throw std::runtime_error("Unsupported tool");
            break;
        }
        case 12: {
            if(!agent||(s!="SOUL.md"&&s!="MEMORY.md"))throw std::runtime_error("Invalid file");
            const auto path=projectRoot/s;
            bool exact=false;
            for(const auto &entry:fs::directory_iterator(projectRoot))
                if(entry.path().filename().string()==s){exact=true;break;}
            if(!exact&&argc==1)return JS_NULL;
#ifndef _WIN32
            auto old=changes::read(path,16384);
            changes::require(old.present==exact,"Filename case mismatch or file changed");
            changes::checkText(c,old.data);
            changes::require(old.data.find('\0')==std::string::npos,"Binary files are unsupported");
            if(argc==3){
                auto stringAt=[&](int i){
                    size_t n=0;
                    auto data=JS_ToCStringLen(c,&n,args[i]);
                    changes::require(data!=nullptr,"Invalid text");
                    std::string value(data,n);JS_FreeCString(c,data);
                    changes::require(n<=16384&&value.find('\0')==std::string::npos,"Text must be at most 16 KiB");
                    return value;
                };
                changes::require(old.present==!JS_IsNull(args[1])&&(!old.present||old.data==stringAt(1)),
                    "File changed on disk. Reopen settings.");
                auto next=old;
                next.present=true;next.data=stringAt(2);
                if(old!=next)changes::install(path,old,next);
                return JS_TRUE;
            }
            return JS_NewStringLen(c,old.data.data(),old.data.size());
#else
            if(argc!=1)throw std::runtime_error("Editing is unavailable on Windows");
            s=explorer::browse(projectRoot,"read",s);
            if(s.size()>16384)throw std::runtime_error("File exceeds 16 KiB");
            break;
#endif
        }
        case 10: {
            std::string record;
            if(argc>1){
                auto data=JS_ToCString(c,args[1]);
                if(!data)return JS_EXCEPTION;
                record=data;
                JS_FreeCString(c,data);
            }
            if(s!=".prompts" && !s.empty() && !history::valid(s))throw std::runtime_error("Invalid ID");
            const auto thread=s;
            s=history::access(s,argc>1?&record:nullptr);
#ifndef _WIN32
            if(agent&&argc>1&&record.empty())fs::remove_all(changes::folder(thread));
#endif
            break;
        }
        case 8: {
            // Parse without running user or model code.
            auto compiled=JS_Eval(c,s.data(),s.size(),"candidate.js",
                                  JS_EVAL_TYPE_MODULE|JS_EVAL_FLAG_COMPILE_ONLY);
            if(JS_IsException(compiled)){
                auto error=JS_GetException(c);
                auto message=JS_ToString(c,error);
                JS_FreeValue(c,error);
                return message;
            }
            JS_FreeValue(c,compiled);
            return JS_NewString(c,"");
        }
        case 9: {
            std::lock_guard guard(summaryMu);
            s=projectId+"/"+s;
            if(s.size()>256)return JS_ThrowRangeError(c,"Session ID too long");
            if(argc>1){
                auto data=JS_ToCString(c,args[1]);
                if(!data)return JS_EXCEPTION;
                std::string value=data;
                JS_FreeCString(c,data);
                if(value.empty()) summaries.erase(s);
                else if(value.size()<=8192){
                    if(!summaries.contains(s) && summaries.size()>=128)summaries.erase(summaries.begin());
                    summaries[s]=value;
                }
                return JS_UNDEFINED;
            }
            auto it=summaries.find(s);
            return JS_NewString(c,it==summaries.end()?"{}":it->second.c_str());
        }
        case 6: return JS_NewBool(c,cancelled.load());
        case 7: {
            std::lock_guard guard(lifecycle);
            current->inference=0;
            return JS_NewBool(c,std::exchange(current->ack,false));
        }
        case 0: {
            std::lock_guard guard(lifecycle);
            if(argc>1){
                if(cancelled) return JS_FALSE;
                if(JS_ToInt32(c,&current->inference,args[1])<0) return JS_EXCEPTION;
            }
            if(fprintf(toEngine,"%s\n",s.c_str())<0||fflush(toEngine)) throw std::runtime_error("Engine offline");
            return JS_TRUE;
        }
        case 1: s=nextEvent(); break;
        case 2:
            s+='\n'; stream->write(s.data(),s.size()); return JS_UNDEFINED;
        case 3: s=inspect(s,false,argc>1?(JS_ToBool(c,args[1])?1:2):0); break;
#ifndef _WIN32
        case 5: {
            if(!agent || s.empty()) return JS_ThrowTypeError(c,"Path required");
            if(s.starts_with("~/") && std::getenv("HOME"))
                s=std::string(std::getenv("HOME"))+s.substr(1);
            auto path=projectRoot/fs::path(s);
            if(fs::is_symlink(path) && !fs::exists(path))
                throw std::runtime_error("Target is a broken symlink");
            s=fs::weakly_canonical(path).string();
            break;
        }
        case 11: {
            if(!agent||argc!=3)throw std::runtime_error("Invalid change operation");
            std::string params[2];
            for(int i=0;i<2;++i){
                auto v=JS_ToCString(c,args[i+1]);
                if(!v)return JS_EXCEPTION;
                params[i]=v; JS_FreeCString(c,v);
            }
            std::lock_guard guard(changes::writeMu);
            return changes::access(c,s,params[0],params[1]);
        }
        case 4: {
            if(!agent || argc!=6) return JS_ThrowTypeError(c,"Agent mode required");
            std::string fields[5];
            for(int i=0;i<5;i++){
                size_t size=0;
                auto v=JS_ToCStringLen(c,&size,args[i+1]);
                if(!v) return JS_EXCEPTION;
                fields[i].assign(v,size); JS_FreeCString(c,v);
                if(fields[i].find('\0')!=std::string::npos)throw std::runtime_error("NUL characters are unsupported");
            }
            if(fields[0]!="shell" && fields[0]!="read" && fields[0]!="list"){
                std::lock_guard guard(changes::writeMu);
                auto target=workspacePath(fields[1],true);
                if(target==projectRoot || target.filename().empty())
                    throw std::runtime_error("Specify a filename, not a directory");
                if(fields[0]=="write"&&!cancelled){
                    fs::create_directories(target.parent_path());
                    workspacePath(fields[1],true);
                }
                if(!fs::is_directory(target.parent_path()))
                    throw std::runtime_error("Parent directory does not exist");
                if(fields[0]=="create" && fs::exists(target))
                    throw std::runtime_error("File exists. Create will not overwrite it.");
                if(fields[0]=="edit" && !fs::is_regular_file(target))
                    throw std::runtime_error("Edit target must be an existing regular file");
                auto x=changes::prepare(fields[1],fields[0]=="create",fields[2],fields[3],fields[0]=="write");
                changes::checkText(c,x.before.data);
                changes::checkText(c,x.after.data);
                if(cancelled)return JS_NULL;
                try{changes::commit(x,fields[4]);}
                catch(const changes::Conflict &e){
                    auto conflict=JS_NewObject(c);
                    changes::prop(c,conflict,"conflict",e.what());
                    return conflict;
                }
                auto obj=JS_NewObject(c);
                changes::prop(c,obj,"key",x.key);
                JS_SetPropertyStr(c,obj,"bytes",JS_NewInt64(c,x.after.data.size()));
                JS_SetPropertyStr(c,obj,"created",JS_NewBool(c,!x.before.present));
                changes::prop(c,obj,"result",(x.before.present?"Edited ":"Created ")+fields[1]);
                return obj;
            }
            if(cancelled) return JS_NULL;
            else if(fields[0]=="shell") s=shell(fields[1]);
            else if(fields[0]=="read"||fields[0]=="list") s=inspect(fields[1],true,fields[0]=="read"?1:2);

            break;
        }
#endif
        }
        return JS_NewStringLen(c,s.data(),s.size());
    }catch(const std::exception &e){return JS_ThrowInternalError(c,"%s",e.what());}
}
// Older Qwen quantizations retain vision_config but omit the visual tensors.
static bool hasVisualPatch(const fs::path &folder){
    const std::string key="\"model.visual.patch_embed.proj.weight\"";
    std::ifstream index(folder/"model.safetensors.index.json");
    if(index){
        std::string line;
        while(std::getline(index,line))if(line.find(key)!=std::string::npos)return true;
        return false;
    }
    std::ifstream file(folder/"model.safetensors",std::ios::binary);
    unsigned char bytes[8];
    if(!file.read(reinterpret_cast<char*>(bytes),8))return false;
    uint64_t size=0;
    for(int i=7;i>=0;--i)size=(size<<8)|bytes[i];
    if(size>100000000)return false;
    std::string header(size,' ');
    return file.read(header.data(),size)&&header.find(key)!=std::string::npos;
}

enum class ModelKind { Text, VisionCandidate, Removed };
static ModelKind modelKind(const fs::path &folder){
    if(folder.empty())return ModelKind::Text;
    std::ifstream config(folder/"config.json");
    if(!config)return ModelKind::Text;
    std::string raw((std::istreambuf_iterator<char>(config)),{});
    auto rt=JS_NewRuntime();
    auto c=JS_NewContext(rt);
    auto obj=JS_ParseJSON(c,raw.data(),raw.size(),"config.json");
    auto type=JS_IsObject(obj)?JS_GetPropertyStr(c,obj,"model_type"):JS_UNDEFINED;
    auto name=JS_ToCString(c,type);
    auto result=name&&std::string_view(name)=="minicpmv4_7"?ModelKind::Removed:ModelKind::Text;
    if(name&&std::string_view(name)=="qwen3_5"){
        auto cfg=JS_GetPropertyStr(c,obj,"vision_config");
        if(JS_IsObject(cfg))result=ModelKind::VisionCandidate;
        JS_FreeValue(c,cfg);
    }
    JS_FreeCString(c,name);JS_FreeValue(c,type);JS_FreeValue(c,obj);
    JS_FreeContext(c);JS_FreeRuntime(rt);
    return result;
}

// The browser sends JSON followed by packed RGB. Only the host chooses a path.
struct TurnImage {
    fs::path path;
    ~TurnImage(){if(!path.empty()){std::error_code ec;fs::remove(path,ec);}}
    void write(int w,int h,const char *pixels){
        path=history::dir/("image-"+current->prefix+"-"+std::to_string(std::random_device{}())+".ppm");
        std::ofstream out;
        out.exceptions(std::ios::failbit|std::ios::badbit);
        out.open(path,std::ios::binary);
        out<<"P6\n"<<w<<" "<<h<<"\n255\n";
        out.write(pixels,w*h*3);
        out.close();
    }
};
static std::string run(const std::string &request="",bool historyOnly=false,const std::string &image=""){
    auto rt=JS_NewRuntime();
    auto c=JS_NewContext(rt);
    auto g=JS_GetGlobalObject(c);
    int op=0;
    for(auto name:{"send","receive","emit","inspect","perform","resolvePath","isStopped","endInference","syntaxIssue","memo","journal","snapshot","contextDocument","toolPage","claimSession"}){
        JS_SetPropertyStr(c,g,name,JS_NewCFunctionMagic(c,native,name,1,JS_CFUNC_generic_magic,op++));
    }
    if(current)JS_SetPropertyStr(c,g,"wirePrefix",JS_NewString(c,current->prefix.c_str()));
    JS_SetPropertyStr(c,g,"historyOnly",JS_NewBool(c,historyOnly));
    JS_SetPropertyStr(c,g,"request",JS_NewStringLen(c,request.data(),request.size()));
    JS_SetPropertyStr(c,g,"uiLanguage",JS_NewString(c,uiLanguage.c_str()));
    JS_SetPropertyStr(c,g,"visionModel",JS_NewBool(c,vision));
    JS_SetPropertyStr(c,g,"turnImage",JS_NewString(c,image.c_str()));
    JS_SetPropertyStr(c,g,"model",JS_NewString(c,model.c_str()));
    JS_SetPropertyStr(c,g,"enabled",JS_NewBool(c,tools));
    JS_SetPropertyStr(c,g,"agent",JS_NewBool(c,agent));
    JS_SetPropertyStr(c,g,"contextLimit",JS_NewInt32(c,contextLimit));
    JS_SetPropertyStr(c,g,"outputLimit",JS_NewInt32(c,outputLimit));
    JS_SetPropertyStr(c,g,"hostInfo",hardwareInfo(c));
    JS_SetPropertyStr(c,g,"projectId",JS_NewString(c,projectId.c_str()));
    JS_SetPropertyStr(c,g,"workspace",JS_NewString(c,projectRoot.string().c_str()));
    auto result=JS_Eval(c,app,sizeof(app)-1,"minlm.js",JS_EVAL_TYPE_GLOBAL);
    bool failed=JS_IsException(result);
    if(failed) result=JS_GetException(c);
    auto p=JS_ToCString(c,result);
    std::string value=p?p:"JS failure";
    JS_FreeCString(c,p); JS_FreeValue(c,result); JS_FreeValue(c,g);
    JS_FreeContext(c); JS_FreeRuntime(rt);
    if(failed) throw std::runtime_error(value);
    return value;
}
struct Settings {
    std::string path,language="en";
    bool thinking=true;
    std::map<std::string,std::string> options{{"--context","8192"},{"--max-tokens","2048"},
        {"--temperature","0.9"},{"--top-p","0.95"},{"--top-k","20"}};

    // Use the embedded JSON codec for paths, Unicode and numeric normalization.
    std::string json(const std::string *input=nullptr){
        auto rt=JS_NewRuntime();
        auto c=JS_NewContext(rt);
        auto obj=input?JS_ParseJSON(c,input->data(),input->size(),"settings.json"):JS_NewObject(c);
        bool valid=JS_IsObject(obj)&&!JS_IsArray(c,obj);
        auto field=[&](std::string key,std::string &v,bool number=false){
            if(!input){
                JS_SetPropertyStr(c,obj,key.c_str(),number?JS_NewFloat64(c,std::stod(v)):JS_NewString(c,v.c_str()));
                return;
            }
            auto val=JS_GetPropertyStr(c,obj,key.c_str());
            if(!JS_IsUndefined(val)){
                if(number?JS_IsNumber(val):JS_IsString(val)){
                    size_t n=0;
                    auto str=JS_ToCStringLen(c,&n,val);
                    if(str)v.assign(str,n);else valid=false;
                    JS_FreeCString(c,str);
                }else valid=false;
            }
            JS_FreeValue(c,val);
        };
        std::string result;
        if(valid){
            field("model",path);field("language",language);
            for(auto &[flag,value]:options){
                auto name=flag.substr(2);
                std::replace(name.begin(),name.end(),'-','_');
                field(name,value,true);
            }
            if(input){
                auto t=JS_GetPropertyStr(c,obj,"thinking");
                if(JS_IsBool(t))thinking=JS_ToBool(c,t);
                else if(!JS_IsUndefined(t))valid=false;
                JS_FreeValue(c,t);
            }else{
                JS_SetPropertyStr(c,obj,"thinking",JS_NewBool(c,thinking));
                auto out=JS_JSONStringify(c,obj,JS_UNDEFINED,JS_NewInt32(c,2));
                auto str=JS_ToCString(c,out);
                if(str)result=str;else valid=false;
                JS_FreeCString(c,str);JS_FreeValue(c,out);
            }
        }
        JS_FreeValue(c,obj);JS_FreeContext(c);JS_FreeRuntime(rt);
        if(!valid||(language!="en"&&language!="zh")||path.find_first_of("\r\n\0",0,3)!=std::string::npos)
            throw std::runtime_error("Invalid settings.json");
        return result;
    }
    void save(const fs::path &file){
        auto data=json();
        auto tmp=file;tmp+="."+std::to_string(std::random_device{}())+".tmp";
        try{
            std::ofstream out;
            out.exceptions(std::ios::badbit|std::ios::failbit);
            out.open(tmp);
#ifndef _WIN32
            fs::permissions(tmp,fs::perms::owner_read|fs::perms::owner_write);
#endif
            out<<data<<"\n";out.close();
            fs::rename(tmp,file);
        }catch(...){std::error_code ec;fs::remove(tmp,ec);throw;}
    }
};
static void validateSettings(const std::map<std::string,std::string> &opts){
    for(auto &[k,v]:opts){
        size_t n=0;
        const auto x=std::stod(v,&n);
        const bool count=k=="--context"||k=="--max-tokens"||k=="--top-k";
        if(n!=v.size()||!std::isfinite(x)||x<0||
           (count&&(v.find_first_not_of("0123456789")!=std::string::npos||x<1||x>(k=="--top-k"?UINT32_MAX:1000000u)))||
           (k=="--temperature"&&x>10)||(k=="--top-p"&&(x<=0||x>1)))
            throw std::runtime_error("Invalid "+k);
    }
    if(std::stoi(opts.at("--context"))<512||std::stoi(opts.at("--context"))<=std::stoi(opts.at("--max-tokens")))
        throw std::runtime_error("Context must be at least 512 and larger than max tokens");
}
int main(int argc,char **argv) try {
    for(int i=2;i<argc;i++) if(std::string_view(argv[i])=="--stdio") return minlm::cli(argc,argv);
    bool explicitModel=argc>1&&!std::string_view(argv[1]).starts_with("--");
#ifndef _WIN32
    tools=agent=!explicitModel;
#endif
    int first=explicitModel?2:1;
    std::vector<std::string> extra;
    for(int i=first;i<argc;i++){
        std::string flag=argv[i];
        if(flag=="--read-workspace"||flag=="--agent"){
            tools=true;agent=flag=="--agent";
#ifdef _WIN32
            if(agent) throw std::runtime_error("Agent mode currently requires macOS or Linux");
#endif
        }else extra.push_back(flag);
    }
    selectProject(openProject(startup));
    auto file=history::dir.parent_path().parent_path()/"settings.json";
    Settings settings;
    if(fs::exists(file)){
        std::ifstream in(file);
        std::string raw((std::istreambuf_iterator<char>(in)),{});
        if(!in||in.bad())throw std::runtime_error("Cannot read settings.json");
        try{settings.json(&raw);validateSettings(settings.options);}
        catch(const std::exception &e){
            auto backup=file;backup+=".invalid-"+std::to_string(std::random_device{}());
            fs::rename(file,backup);
            std::cerr<<e.what()<<". Saved original to "<<backup<<"\n";
            settings=Settings{};
        }
    }
    if(!fs::exists(file))settings.save(file);
    uiLanguage=settings.language;
    std::vector<std::string> engineArgs{argv[0],explicitModel?argv[1]:settings.path};
    auto optsAtLaunch=settings.options;
    bool think=settings.thinking;
    for(size_t i=0;i<extra.size();++i){
        auto flag=extra[i];
        if(flag=="--thinking"||flag=="--no-thinking")think=flag=="--thinking";
        else if(optsAtLaunch.contains(flag)){
            if(++i==extra.size())throw std::runtime_error("Missing value for "+flag);
            optsAtLaunch[flag]=extra[i];
        }else engineArgs.push_back(flag);
    }
    validateSettings(optsAtLaunch);
    for(auto &[k,v]:optsAtLaunch)engineArgs.insert(engineArgs.end(),{k,v});
    engineArgs.push_back(think?"--thinking":"--no-thinking");
    if(std::find(engineArgs.begin(),engineArgs.end(),"--batch-size")==engineArgs.end())
        engineArgs.insert(engineArgs.end(),{"--batch-size","2"});
    if(std::find(engineArgs.begin(),engineArgs.end(),"--stats")==engineArgs.end())engineArgs.push_back("--stats");
    auto boot=[&](std::vector<std::string> &args){
        if(args[1].empty())throw std::runtime_error("Select a model first");
        if(modelKind(args[1])==ModelKind::Removed)throw std::runtime_error("MiniCPM-V is no longer supported");
        std::vector<char*> av;
        for(auto &arg:args)av.push_back(arg.data());
        launch(static_cast<int>(av.size()),av.data());
        if(receive().find("\"ready\"")==std::string::npos)throw std::runtime_error("Model did not become ready");
        offline=false;
        reader=std::thread(dispatch);
    };
    auto unload=[]{
        if(toEngine){interruptEngine();if(reader.joinable())reader.join();reapEngine();}
        summaries.clear();
    };
    struct Cleanup { decltype(unload)& close; ~Cleanup(){close();} } cleanup{unload};
    auto configure=[&](const std::vector<std::string> &args){
        vision=modelKind(args[1])==ModelKind::VisionCandidate&&hasVisualPatch(args[1]);
        model=fs::path(args[1]).lexically_normal().filename().string();
        for(size_t i=2;i+1<args.size();++i){
            if(args[i]=="--context")contextLimit=std::stoi(args[i+1]);
            if(args[i]=="--max-tokens")outputLimit=std::stoi(args[i+1]);
        }
    };
    configure(engineArgs);
    if(!engineArgs[1].empty()){
        try{boot(engineArgs);}
        catch(const std::exception &e){
            unload();
            if(explicitModel)throw;
            std::cerr<<"Saved model unavailable: "<<e.what()<<"\n";
            engineArgs[1].clear();configure(engineArgs);
        }
    }
    std::mutex htmlMu;
    auto html=run();
    httplib::Server server;
    server.set_payload_max_length(65536+1536*1536*3);
    std::shared_mutex busy;
    std::mutex navigation;
    std::random_device rd;
    std::string key;
    for(int i=0;i<8;i++) key+=std::to_string(rd());
    auto port=server.bind_to_any_port("127.0.0.1");
    if(port<=0) throw std::runtime_error("Cannot bind loopback");
    auto host="127.0.0.1:"+std::to_string(port);
    server.Get("/markdown-it.js",[&](auto &req,auto &res){
        if(req.get_header_value("Host")!=host){res.status=403;return;}
        res.set_content(markdown,sizeof(markdown)-1,"application/javascript; charset=utf-8");
    });
    server.Get("/",[&](auto &req,auto &res){
        if(req.get_header_value("Host")!=host){res.status=403;return;}
        res.set_header("X-Frame-Options","DENY");
        res.set_header("Referrer-Policy","no-referrer");
        std::lock_guard guard(htmlMu);
        res.set_header("Cache-Control","no-store");
        res.set_content(html,"text/html; charset=utf-8");
    });
    auto authorized=[&](const httplib::Request &req){
        return req.get_header_value("Host")==host && req.get_header_value("X-Key")==key &&
               req.get_header_value("Origin")=="http://"+host;
    };
    server.Post("/language",[&](const httplib::Request &req,httplib::Response &res){
        if(!authorized(req)){res.status=403;return;}
        std::unique_lock lock(busy,std::try_to_lock);
        if(!lock){res.status=409;return;}
        std::lock_guard guardNav(navigation);
        auto value=req.get_param_value("language");
        if(value!="en"&&value!="zh"){res.status=400;return;}
        try{
            uiLanguage=value;
            auto page=run();
            auto saved=settings;saved.language=value;saved.save(file);
            settings=std::move(saved);
            std::lock_guard guard(htmlMu);html=std::move(page);res.status=204;
        }catch(...){uiLanguage=settings.language;res.status=500;}
    });
    server.Post("/model",[&](const httplib::Request &req,httplib::Response &res){
        if(!authorized(req)){res.status=403;return;}
        std::unique_lock lock(busy,std::try_to_lock);
        if(!lock){res.status=409;return;}
        res.set_header("Cache-Control","no-store");
        std::vector<std::string> next{engineArgs[0],engineArgs[1]};
        std::map<std::string,std::string> opts{
            {"--context",std::to_string(contextLimit)},{"--max-tokens",std::to_string(outputLimit)},
            {"--temperature","0.6"},{"--top-p","0.95"},{"--top-k","20"}};
        bool thinking=false;
        for(size_t i=2;i<engineArgs.size();++i){
            auto flag=engineArgs[i];
            if(flag=="--thinking"||flag=="--no-thinking")thinking=flag=="--thinking";
            else if(opts.contains(flag)&&i+1<engineArgs.size())opts[flag]=engineArgs[++i];
            else next.push_back(flag);
        }
        if(req.body.empty()){
            std::string data=engineArgs[1]+"\n"+opts["--context"]+"\n"+opts["--max-tokens"]+"\n"+
                opts["--temperature"]+"\n"+opts["--top-p"]+"\n"+opts["--top-k"]+"\n"+(thinking?"1":"0");
            std::error_code ec;
            auto hub=std::getenv("HOME")?fs::path(std::getenv("HOME"))/"model-hub":fs::path(engineArgs[1]).parent_path();
            for(auto it=fs::directory_iterator(hub,ec);!ec&&it!=fs::directory_iterator();it.increment(ec)){
                auto path=it->path();
                if(fs::is_regular_file(path/"config.json",ec)&&modelKind(path)!=ModelKind::Removed&&path.string().find_first_of("\r\n")==std::string::npos)
                    data+="\n"+path.string();
            }
            res.set_content(data,"text/plain; charset=utf-8");return;
        }
        try{
            auto path=req.get_param_value("path");
            if(path.starts_with("~/")&&std::getenv("HOME"))path=std::string(std::getenv("HOME"))+path.substr(1);
            if(path.empty()||path.find_first_of("\r\n")!=std::string::npos||path.find('\0')!=std::string::npos||
               !fs::is_regular_file(fs::path(path)/"config.json"))
                throw std::runtime_error("Select a model directory containing config.json");
            if(modelKind(path)==ModelKind::Removed)throw std::runtime_error("MiniCPM-V is no longer supported");
            next[1]=fs::canonical(path).string();
            for(auto &[k,v]:opts){
                if(k=="--top-k"&&!req.has_param("top-k")){next.push_back(k);next.push_back(v);continue;}
                v=req.get_param_value(k.substr(2));
                next.push_back(k);next.push_back(v);
            }
            validateSettings(opts);
            next.push_back(req.get_param_value("thinking")=="1"?"--thinking":"--no-thinking");
        }catch(const std::exception &e){res.status=400;res.set_content(e.what(),"text/plain");return;}
        std::lock_guard guardNav(navigation);
        unload();
        try{
            boot(next);configure(next);
            auto page=run();
            Settings saved{next[1],settings.language,next.back()=="--thinking",opts};
            saved.save(file);
            settings=std::move(saved);
            {std::lock_guard guard(htmlMu);html=std::move(page);}
            engineArgs.swap(next);res.status=204;
        }catch(const std::exception &e){
            unload();configure(engineArgs);
            if(engineArgs[1].empty()){res.status=500;res.set_content(e.what(),"text/plain");return;}
            try{boot(engineArgs);res.set_content(std::string(e.what())+". Previous model restored.","text/plain");}
            catch(...){unload();res.set_content("Load failed. Restart or select another model.","text/plain");}
            res.status=500;
        }
    });
#ifndef _WIN32
    server.Post("/process",[&](const httplib::Request &req,httplib::Response &res){
        if(!agent||!authorized(req)){res.status=403;return;}
        std::unique_lock lock(navigation);
        if(!lock){res.status=409;return;}
        if(!selectProject(req.get_header_value("X-Project"))){res.status=404;return;}
        try{
            int id=req.has_param("id")?std::stoi(req.get_param_value("id")):0;
            auto result=jobs::control(req.has_param("stop")?"stop_process":"process_status",id,"",0,0,8192);
            res.set_content(result,"text/plain; charset=utf-8");
        }catch(const std::exception &e){res.status=400;res.set_content(e.what(),"text/plain");}
    });
#endif
    server.Post("/project",[&](auto &req,auto &res){
        if(!agent || !authorized(req)){res.status=403;return;}
        std::unique_lock lock(navigation);
        if(!lock){res.status=409;return;}
        res.set_header("Cache-Control","no-store");
        try{
            auto name=req.body;
            if(name.find_first_of("\r\n")!=std::string::npos || name.find(char(0))!=std::string::npos){
                res.status=400;return;
            }
            if(name.starts_with("~/") && std::getenv("HOME"))name=std::string(std::getenv("HOME"))+name.substr(1);
            fs::path root=name.empty()?startup:fs::path(name);
            if(!root.is_absolute()){res.status=400;return;}
            if(req.get_header_value("X-Create")=="1"){
                if(name.empty() || !fs::create_directory(root)){res.status=422;return;}
            }
            if(!fs::is_directory(root)){res.status=404;return;}
            root=fs::canonical(root);
            auto id=openProject(root);
            history::dir=projects.at("0").store;
            auto recent=history::access(".projects",nullptr);
            auto path=root.string();
            if(root!=startup && ("\n"+recent).find("\n"+path+"\n")==std::string::npos){
                history::access(".projects",&path);
                recent+=path+"\n";
            }
            res.set_content(id+"\n"+path+"\n"+startup.string()+"\n"+recent,"text/plain; charset=utf-8");
        }catch(const std::exception &){res.status=503;}
    });
    server.Post("/explore",[&](auto &req,auto &res){
        if(!agent || !authorized(req)){res.status=403;return;}
        res.set_header("Cache-Control","no-store");
        fs::path root;
        {
            std::unique_lock lock(navigation);
            if(!lock){res.status=409;return;}
            auto it=projects.find(req.get_header_value("X-Project"));
            if(it==projects.end()){res.status=404;return;}
            root=it->second.root;
        }
        try{
            explorer::check(fs::canonical(root)==root,"Project path changed");
            auto op=req.get_header_value("X-View");
            auto data=(op=="read"||op=="list"||op=="search")?
                explorer::browse(root,op,req.body):explorer::inspectGit(root,op,req.body);
            res.set_content(data,"application/octet-stream");
        }catch(const fs::filesystem_error &){
            res.status=422;res.set_content("File missing or inaccessible","text/plain");
        }catch(const std::exception &e){
            res.status=422;res.set_content(e.what(),"text/plain");
        }
    });
    server.Post("/history",[&](auto &req,auto &res){
        if(!authorized(req)){res.status=403;return;}
        std::unique_lock lock(navigation);
        if(!lock){res.status=409;return;}
        res.set_header("Cache-Control","no-store");
        if(!selectProject(req.get_header_value("X-Project"))){res.status=404;return;}
        try{res.set_content(run(req.body,true),"application/json");}
        catch(const std::exception &){res.status=400;}
    });
    server.Post("/stop",[&](auto &req,auto &res){
        if(!authorized(req)){res.status=403;return;}
        std::lock_guard guard(lifecycle);
        for(auto &[_,t]:turns)if(t->id==req.body&&!t->stop->exchange(true)){
            if(t->inference&&!offline){
                t->ack=fprintf(toEngine,"{\"id\":\"%s:stop\",\"method\":\"cancel\",\"target_id\":\"%s:%d\"}\n",
                    t->prefix.c_str(),t->prefix.c_str(),t->inference)>=0 && fflush(toEngine)==0;
            }
            res.status=204;return;
        }
        res.status=409;

    });
    server.Post("/turn",[&](auto &req,auto &res){
        if(!authorized(req)){res.status=403;return;}
        int w=0,h=0;
        if(req.has_header("X-Image-Size")){
            std::istringstream size(req.get_header_value("X-Image-Size"));
            char x,extra;
            if(!(size>>w>>x>>h)||x!='x'||(size>>extra)||w<1||h<1||w>1536||h>1536){
                res.status=400;return;
            }
        }
        if(req.body.size()<=size_t(w*h*3)||req.body.size()-w*h*3>65536){res.status=413;return;}
        auto id=req.get_header_value("X-Turn");
        res.set_chunked_content_provider("application/x-ndjson",[&,body=req.body,w,h,id,project=req.get_header_value("X-Project")](size_t,httplib::DataSink &sink){
            if(offline){
                std::unique_lock reload(busy,std::try_to_lock);
                if(reload&&!offline)reload.unlock();
                else if(reload&&!engineArgs[1].empty()){
                    std::lock_guard guard(navigation);
                    try{unload();boot(engineArgs);}catch(...){unload();}
                }
            }
            std::shared_lock lock(busy,std::try_to_lock);
            if(!lock){
                std::string msg="{\"event\":\"error\",\"message\":\"Engine busy\"}\n";
                sink.write(msg.data(),msg.size()); sink.done(); return true;
            }
            if(engineArgs[1].empty()){
                std::string msg=R"({"event":"error","message":"Select a model first"})";
                msg+='\n';sink.write(msg.data(),msg.size());sink.done();return true;
            }
            std::unique_lock nav(navigation);
            if(!selectProject(project)){
                std::string msg=R"({"event":"error","message":"Project unavailable. Reopen the folder."})";
                msg+='\n';sink.write(msg.data(),msg.size());sink.done();return true;
            }
            nav.unlock();
            auto notify=[&](const std::string &line){sink.write(line.data(),line.size());};
            Turn task;
            cancelled=false;
            {
                std::lock_guard guard(lifecycle);
                task.prefix=std::to_string(++sequence);
                task.id=id.empty()?"local-"+task.prefix:id;
                task.stop=&cancelled;
                if(offline||turns.size()>=4||std::any_of(turns.begin(),turns.end(),[&](auto &v){return v.second->id==task.id;})){
                    notify("{\"event\":\"error\",\"message\":\"Engine unavailable or task limit reached\"}\n");
                    sink.done();return true;
                }
                turns.emplace(task.prefix,&task);
            }
            stream=&sink;activeId=task.id;current=&task;
            bool failed=false;
            try{
                TurnImage image;
                if(w&&!vision)throw std::runtime_error("Image requires a vision model");
                auto n=body.size()-w*h*3;
                if(w)image.write(w,h,body.data()+n);
                run(body.substr(0,n),false,image.path.string());
            }
            catch(const std::exception &e){failed=true;std::cerr<<e.what()<<std::endl;}
            {
                std::lock_guard guard(lifecycle);
                turns.erase(task.prefix);
            }
            current=nullptr;stream=nullptr;
            bool stopped=cancelled.exchange(false);
#ifndef _WIN32
            if(agent)jobs::finishTurn(task.id,stopped||failed);
#endif
            if(stopped && !failed) notify("{\"event\":\"stopped\"}\n");
            else if(failed) notify("{\"event\":\"error\",\"message\":\"Execution failed. Check the terminal.\"}\n");
            sink.done();return true;
        });
    });
    std::cout<<"http://"<<host<<"/#"<<key<<std::endl;
#ifndef _WIN32
    signal(SIGTERM,requestExit);
    signal(SIGINT,requestExit);
    std::atomic<bool> finished{false};
    std::thread shutdown([&]{
        while(!finished&&!exitRequested)std::this_thread::sleep_for(std::chrono::milliseconds(80));
        if(exitRequested){
            {std::lock_guard guard(lifecycle);for(auto &[_,t]:turns)*t->stop=true;interruptEngine();}
            server.stop();
        }
    });
#endif
    bool ok=server.listen_after_bind();
#ifndef _WIN32
    finished=true;shutdown.join();
#endif
    unload();
    return ok?0:1;
}catch(const std::exception &e){std::cerr<<e.what()<<std::endl;return 1;}
