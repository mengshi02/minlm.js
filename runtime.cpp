#include "httplib.h"
#include "quickjs.h"
#include <fstream>
const char *source();
#include <filesystem>
#include <iostream>
#include <random>
#include <unordered_map>
#include <atomic>
#include <mutex>
#include <csignal>
#ifdef _WIN32
#include <process.h>
#include <io.h>
#include <fcntl.h>
#else
#include <sys/wait.h>
#endif
#ifndef _WIN32
#include <sys/utsname.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#endif
namespace fs = std::filesystem;
#include "history.h"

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
        put("cores",std::to_string(cores)+" 核");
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
static std::unordered_map<std::string,std::string> summaries;

namespace minlm { int cli(int, char**); }
static FILE *toEngine, *fromEngine;
static bool tools,agent;
static int outputLimit=2048, contextLimit=2048;
static std::string model;
static httplib::DataSink *stream;

static std::mutex lifecycle;
static std::string activeId;
// Protected by lifecycle. Only the serialized turn owner reads stdout.
static int32_t inferenceId=0;
static bool awaitingCancel=false;
static std::atomic<bool> cancelled{false};
#ifdef _WIN32
static HANDLE engineHandle=nullptr;
#else
static pid_t enginePid=-1;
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
    if(enginePid>0) kill(enginePid,SIGKILL);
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
// Only touched under the request mutex. The server and model retain their
// original cwd, including for relative model paths and engine relaunches.
static const fs::path startup=fs::canonical(fs::current_path());
static fs::path projectRoot=startup;
static std::string projectId;
struct Project {fs::path root,store;};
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
    if(!tools) throw std::runtime_error("未开启工作区工具");
    // Absolute paths here must already have been resolved by resolvePath.
    if(resolvedPath && p.is_absolute()){
        if(fs::weakly_canonical(p)!=p || fs::is_symlink(p))
            throw std::runtime_error("目标路径已变化，请重新确认");
        return p;
    }
    if(p.has_root_path()) throw std::runtime_error("目标超出工作区 "+projectRoot.string()+"，请使用项目内的相对路径");
    fs::path target=projectRoot;
    for(const auto &part:p){
        if(part==".") continue;
        if(part==".." || part.string().starts_with(".") || part=="node_modules")
            throw std::runtime_error("路径包含上级目录、隐藏目录或 node_modules");
        target/=part;
        if(fs::is_symlink(target)) throw std::runtime_error("不允许通过符号链接访问文件");
    }
    return target;
}
#include "actions.h"
#include "explorer.h"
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
        case 12: {
            if(!agent||(s!="SOUL.md"&&s!="MEMORY.md"))throw std::runtime_error("无效文件");
            const auto path=projectRoot/s;
            bool exact=false;
            for(const auto &entry:fs::directory_iterator(projectRoot))
                if(entry.path().filename().string()==s){exact=true;break;}
            if(!exact&&argc==1)return JS_NULL;
#ifndef _WIN32
            auto old=changes::read(path,16384);
            changes::require(old.present==exact,"文件名大小写不一致或文件已变化");
            changes::checkText(c,old.data);
            changes::require(old.data.find('\0')==std::string::npos,"不支持二进制文件");
            if(argc==3){
                auto stringAt=[&](int i){
                    size_t n=0;
                    auto data=JS_ToCStringLen(c,&n,args[i]);
                    changes::require(data!=nullptr,"无效文本");
                    std::string value(data,n);JS_FreeCString(c,data);
                    changes::require(n<=16384&&value.find('\0')==std::string::npos,"仅支持 16 KiB 内的文本");
                    return value;
                };
                changes::require(old.present==!JS_IsNull(args[1])&&(!old.present||old.data==stringAt(1)),
                    "磁盘内容已变化，请重新打开设置");
                auto next=old;
                next.present=true;next.data=stringAt(2);
                if(old!=next)changes::install(path,old,next);
                return JS_TRUE;
            }
            return JS_NewStringLen(c,old.data.data(),old.data.size());
#else
            if(argc!=1)throw std::runtime_error("Windows 暂不支持编辑");
            s=explorer::browse(projectRoot,"read",s);
            if(s.size()>16384)throw std::runtime_error("文件超过 16 KiB");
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
            inferenceId=0;
            return JS_NewBool(c,std::exchange(awaitingCancel,false));
        }
        case 0: {
            std::lock_guard guard(lifecycle);
            if(argc>1){
                if(cancelled) return JS_FALSE;
                if(JS_ToInt32(c,&inferenceId,args[1])<0) return JS_EXCEPTION;
            }
            if(fprintf(toEngine,"%s\n",s.c_str())<0||fflush(toEngine)) throw std::runtime_error("Engine offline");
            return JS_TRUE;
        }
        case 1: s=receive(); break;
        case 2:
            s+='\n'; stream->write(s.data(),s.size()); return JS_UNDEFINED;
        case 3: s=inspect(s,false,argc>1?(JS_ToBool(c,args[1])?1:2):0); break;
#ifndef _WIN32
        case 5: {
            if(!agent || s.empty()) return JS_ThrowTypeError(c,"需要指定路径");
            if(s.starts_with("~/") && std::getenv("HOME"))
                s=std::string(std::getenv("HOME"))+s.substr(1);
            auto path=projectRoot/fs::path(s);
            if(fs::is_symlink(path) && !fs::exists(path))
                throw std::runtime_error("目标是失效的符号链接");
            s=fs::weakly_canonical(path).string();
            break;
        }
        case 11: {
            if(!agent||argc!=3)throw std::runtime_error("变更操作无效");
            std::string params[2];
            for(int i=0;i<2;++i){
                auto v=JS_ToCString(c,args[i+1]);
                if(!v)return JS_EXCEPTION;
                params[i]=v; JS_FreeCString(c,v);
            }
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
                if(fields[i].find('\0')!=std::string::npos)throw std::runtime_error("不支持 NUL 字符");
            }
            if(fields[0]!="shell" && fields[0]!="read" && fields[0]!="list"){
                auto target=workspacePath(fields[1],true);
                if(target==projectRoot || target.filename().empty())
                    throw std::runtime_error("请指定文件名，不能写入目录");
                if(!fs::is_directory(target.parent_path()))
                    throw std::runtime_error("父目录不存在");
                if(fields[0]=="create" && fs::exists(target))
                    throw std::runtime_error("目标已存在，创建操作不会覆盖已有文件");
                if(fields[0]=="edit" && !fs::is_regular_file(target))
                    throw std::runtime_error("编辑目标不存在或不是普通文件");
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
static std::string run(const std::string &request="",bool historyOnly=false){
    auto rt=JS_NewRuntime();
    auto c=JS_NewContext(rt);
    auto g=JS_GetGlobalObject(c);
    int op=0;
    for(auto name:{"send","receive","emit","inspect","perform","resolvePath","isStopped","endInference","syntaxIssue","memo","journal","snapshot","contextDocument"}){
        JS_SetPropertyStr(c,g,name,JS_NewCFunctionMagic(c,native,name,1,JS_CFUNC_generic_magic,op++));
    }
    JS_SetPropertyStr(c,g,"historyOnly",JS_NewBool(c,historyOnly));
    JS_SetPropertyStr(c,g,"request",JS_NewStringLen(c,request.data(),request.size()));
    JS_SetPropertyStr(c,g,"model",JS_NewString(c,model.c_str()));
    JS_SetPropertyStr(c,g,"enabled",JS_NewBool(c,tools));
    JS_SetPropertyStr(c,g,"agent",JS_NewBool(c,agent));
    JS_SetPropertyStr(c,g,"contextLimit",JS_NewInt32(c,contextLimit));
    JS_SetPropertyStr(c,g,"outputLimit",JS_NewInt32(c,outputLimit));
    JS_SetPropertyStr(c,g,"hostInfo",hardwareInfo(c));
    JS_SetPropertyStr(c,g,"projectId",JS_NewString(c,projectId.c_str()));
    JS_SetPropertyStr(c,g,"workspace",JS_NewString(c,projectRoot.string().c_str()));
    auto result=JS_Eval(c,source(),strlen(source()),"minlm.js",JS_EVAL_TYPE_GLOBAL);
    bool failed=JS_IsException(result);
    if(failed) result=JS_GetException(c);
    auto p=JS_ToCString(c,result);
    std::string value=p?p:"JS failure";
    JS_FreeCString(c,p); JS_FreeValue(c,result); JS_FreeValue(c,g);
    JS_FreeContext(c); JS_FreeRuntime(rt);
    if(failed) throw std::runtime_error(value);
    return value;
}
int main(int argc,char **argv) try {
    if(argc<2){std::cerr<<"Usage: minlm-agent MODEL_DIR [--read-workspace | --agent] [engine options]\n";return 1;}
    for(int i=2;i<argc;i++) if(std::string_view(argv[i])=="--stdio") return minlm::cli(argc,argv);
    for(int i=2;i<argc;i++) if(std::string_view(argv[i])=="--read-workspace" || std::string_view(argv[i])=="--agent"){
        agent=std::string_view(argv[i])=="--agent";
#ifdef _WIN32
        if(agent) throw std::runtime_error("Agent mode currently requires macOS or Linux");
#endif
        tools=true; std::move(argv+i+1,argv+argc,argv+i); --argc; break;
    }
    for(int i=2;i+1<argc;i++){
        if(std::string_view(argv[i])=="--context") contextLimit=std::stoi(argv[i+1]);
        if(std::string_view(argv[i])=="--max-tokens") outputLimit=std::stoi(argv[i+1]);
    }
    selectProject(openProject(startup));
    model=fs::path(argv[1]).lexically_normal().filename().string();
    launch(argc,argv);
    if(receive().find("\"ready\"")==std::string::npos) throw std::runtime_error("Expected ready");
    auto html=run();
    httplib::Server server;
    server.set_payload_max_length(65536);
    std::mutex busy;
    std::random_device rd;
    std::string key;
    for(int i=0;i<8;i++) key+=std::to_string(rd());
    auto port=server.bind_to_any_port("127.0.0.1");
    if(port<=0) throw std::runtime_error("Cannot bind loopback");
    auto host="127.0.0.1:"+std::to_string(port);
    server.Get("/",[&](auto &req,auto &res){
        if(req.get_header_value("Host")!=host){res.status=403;return;}
        res.set_header("X-Frame-Options","DENY");
        res.set_header("Referrer-Policy","no-referrer");
        res.set_content(html,"text/html; charset=utf-8");
    });
    auto authorized=[&](const httplib::Request &req){
        return req.get_header_value("Host")==host && req.get_header_value("X-Key")==key &&
               req.get_header_value("Origin")=="http://"+host;
    };
    server.Post("/project",[&](auto &req,auto &res){
        if(!agent || !authorized(req)){res.status=403;return;}
        std::unique_lock lock(busy,std::try_to_lock);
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
            std::unique_lock lock(busy,std::try_to_lock);
            if(!lock){res.status=409;return;}
            auto it=projects.find(req.get_header_value("X-Project"));
            if(it==projects.end()){res.status=404;return;}
            root=it->second.root;
        }
        try{
            explorer::check(fs::canonical(root)==root,"项目路径已变化");
            auto op=req.get_header_value("X-View");
            auto data=(op=="read"||op=="list"||op=="search")?
                explorer::browse(root,op,req.body):explorer::inspectGit(root,op,req.body);
            res.set_content(data,"application/octet-stream");
        }catch(const fs::filesystem_error &){
            res.status=422;res.set_content("文件不存在或不可访问","text/plain");
        }catch(const std::exception &e){
            res.status=422;res.set_content(e.what(),"text/plain");
        }
    });
    server.Post("/history",[&](auto &req,auto &res){
        if(!authorized(req)){res.status=403;return;}
        std::unique_lock lock(busy,std::try_to_lock);
        if(!lock){res.status=409;return;}
        res.set_header("Cache-Control","no-store");
        if(!selectProject(req.get_header_value("X-Project"))){res.status=404;return;}
        try{res.set_content(run(req.body,true),"application/json");}
        catch(const std::exception &){res.status=400;}
    });
    server.Post("/stop",[&](auto &req,auto &res){
        if(!authorized(req)){res.status=403;return;}
        std::lock_guard guard(lifecycle);
        if(activeId.empty() || req.body!=activeId || cancelled){res.status=409;return;}
        cancelled=true;
        if(inferenceId){
            // A target that just finished still gets an ACK (cancelled:false).
            if(fprintf(toEngine,"{\"id\":\"stop\",\"method\":\"cancel\",\"target_id\":%d}\n",inferenceId)>=0 &&
               fflush(toEngine)==0) awaitingCancel=true;
            else interruptEngine();
        }
        res.status=204;
    });
    server.Post("/turn",[&](auto &req,auto &res){
        if(!authorized(req)){res.status=403;return;}
        auto id=req.get_header_value("X-Turn");
        res.set_chunked_content_provider("application/x-ndjson",[&,body=req.body,id,project=req.get_header_value("X-Project")](size_t,httplib::DataSink &sink){
            std::unique_lock lock(busy,std::try_to_lock);
            if(!lock){
                std::string msg="{\"event\":\"error\",\"message\":\"Engine busy\"}\n";
                sink.write(msg.data(),msg.size()); sink.done(); return true;
            }
            if(!selectProject(project)){
                std::string msg=R"({"event":"error","message":"项目不可用，请重新打开目录"})";
                msg+='\n';sink.write(msg.data(),msg.size());sink.done();return true;
            }
            stream=&sink;
            auto notify=[&](const std::string &line){ sink.write(line.data(),line.size()); };
            bool failed=false;
            try{
                bool loading=!toEngine;
                {
                    std::lock_guard guard(lifecycle);
                    if(loading) launch(argc,argv);
                    activeId=id;
                }
                if(loading){
                    notify("{\"event\":\"notice\",\"message\":\"正在重新加载模型…\"}\n");
                    if(receive().find("\"ready\"")==std::string::npos) throw std::runtime_error("Expected ready");
                }
                run(body);
            }catch(const std::exception &e){
                failed=true;
                std::cerr<<e.what()<<std::endl;
            }
            bool stopped;
            {
                std::lock_guard guard(lifecycle);
                activeId.clear();
                stopped=cancelled.exchange(false);
                inferenceId=0;
                awaitingCancel=false;
                if(failed) summaries.clear();
                if(failed && toEngine){
                    interruptEngine();
                    reapEngine();
                }
            }
            if(stopped && !failed) notify("{\"event\":\"stopped\"}\n");
            else if(failed) notify("{\"event\":\"error\",\"message\":\"执行失败，请查看终端。下次请求将重新加载模型。\"}\n");
            sink.done();return true;
        });
    });
    std::cout<<"http://"<<host<<"/#"<<key<<std::endl;
    return server.listen_after_bind()?0:1;
}catch(const std::exception &e){std::cerr<<e.what()<<std::endl;return 1;}
