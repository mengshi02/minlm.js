#pragma once
// Per-project immutable snapshots. The browser supplies a thread and opaque key only.
#include <sstream>
#include <cerrno>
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
        require(n>0,"保存文件失败");i+=size_t(n);
    }
    require(fsync(fd)==0,"同步文件失败");
}
static File read(const fs::path &path,size_t max=limit){
    require(path.is_absolute() && fs::weakly_canonical(path)==path && !fs::is_symlink(path),
            "路径已变化或包含符号链接");
    Handle h{open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK)};
    if(h.fd<0&&errno==ENOENT)return {};
    struct stat st{};
    require(h.fd>=0 && fstat(h.fd,&st)==0 && S_ISREG(st.st_mode) && st.st_nlink==1,
            "无法读取文件，或目标不是单链接普通文件");
    require(size_t(st.st_size)<=max,"文件超过可撤销大小限制");
    File f{true,unsigned(st.st_mode&0777),{}};
    char buf[8192];
    for(;;){
        auto n=::read(h.fd,buf,sizeof buf);
        if(n<0&&errno==EINTR)continue;
        require(n>=0&&f.data.size()+size_t(n)<=max,"文件读取失败或已变化");
        if(!n)break;
        f.data.append(buf,size_t(n));
    }
    require(f.data.size()==size_t(st.st_size),"读取期间文件已变化");
    return f;
}
static fs::path folder(const std::string &thread){
    require(history::valid(thread),"会话 ID 无效");
    auto dir=fs::absolute(history::dir)/("changes-"+thread);
    require(!fs::is_symlink(dir)&&fs::canonical(dir.parent_path())==dir.parent_path(),"快照目录发生变化");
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
    require(whole||x.before.present!=create,"目标已存在或原文件不存在");
    x.after=x.before;
    x.after.present=true;
    if(whole||create)x.after.data=to;
    else{
        auto at=x.before.data.find(from);
        require(!from.empty()&&at!=std::string::npos&&x.before.data.find(from,at+1)==std::string::npos,
                "Expected one exact text match");
        x.after.data.replace(at,from.size(),to);
    }
    require(x.before.data.find('\0')==std::string::npos&&x.after.data.find('\0')==std::string::npos,"仅支持文本文件");
    require(x.after.data.size()<=limit,"变更后的文件超过 1 MiB");
    require(x.after!=x.before,"内容没有变化");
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
    require(h.fd>=0,"无法创建撤销快照");
    try{writeAll(h.fd,checksum(x.key+body)+"\n"+body);}
    catch(...){unlink(p.c_str());throw;}
}
static Change load(const fs::path &p,const std::string &key){
    const auto bytes=read(p,3*limit).data;
    auto nl=bytes.find('\n');
    require(nl!=std::string::npos&&bytes.substr(0,nl)==checksum(key+bytes.substr(nl+1)),"快照损坏或已失效");
    std::istringstream in(bytes.substr(nl+1));
    Change x; x.key=key;
    size_t pathLen=0,oldLen=0;
    require(bool(in>>x.before.present>>x.before.mode>>pathLen>>oldLen)&&in.get()=='\n'&&
            pathLen>0&&pathLen<65536&&oldLen<=limit&&x.before.mode<=0777,"快照格式错误");
    auto data=bytes.substr(nl+1+size_t(in.tellg()));
    require(data.size()>=pathLen+oldLen&&data.size()-pathLen-oldLen<=limit &&
            data.find('\0')==std::string::npos,"快照长度错误");
    x.path=data.substr(0,pathLen);
    x.before.data=data.substr(pathLen,oldLen);
    x.after={true,x.before.mode,data.substr(pathLen+oldLen)};
    return x;
}
struct Conflict : std::runtime_error {using std::runtime_error::runtime_error;};
static void install(const fs::path &target,const File &expected,const File &desired){
    const char *conflict="文件已被修改、删除或替换。为保护现有内容，未执行操作。";
    if(read(target)!=expected)throw Conflict(conflict);
    if(!desired.present){
        require(unlink(target.c_str())==0,"无法撤销文件创建");
    }else{
        auto tmp=(target.parent_path()/".minlm-XXXXXX").string();
        Handle h{mkstemp(tmp.data())};
        require(h.fd>=0,"无法创建临时文件");
        try{
            writeAll(h.fd,desired.data);
            require(fchmod(h.fd,desired.mode)==0,"无法恢复文件权限");
            if(read(target)!=expected)throw Conflict(conflict);
            if(expected.present)require(rename(tmp.c_str(),target.c_str())==0,"替换文件失败");
            else require(link(tmp.c_str(),target.c_str())==0,"目标已存在或创建失败");
        }catch(...){unlink(tmp.c_str());throw;}
        if(!expected.present)unlink(tmp.c_str());
    }
    require(read(target)==desired,"操作后内容核验失败，请检查磁盘");
}
static void commit(const Change &x,const std::string &thread){
    auto dir=folder(thread);
    if(mkdir(dir.c_str(),0700)!=0)require(errno==EEXIST&&fs::is_directory(dir),"无法创建撤销目录");
    auto snap=dir/(x.key+".applied");
    save(x,snap);
    try{
        require(!cancelled,"本轮已停止");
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
    require(p!=nullptr,"无法解码文件");
    bool valid=n==bytes.size()&&!memcmp(p,bytes.data(),n);
    JS_FreeCString(c,p);
    require(valid,"Diff 仅支持 UTF-8 文本");
}
static JSValue access(JSContext *c,const std::string &thread,const std::string &key,const std::string &op){
    require(key.size()==32&&key.find_first_not_of("0123456789abcdef")==key.npos,"无效的变更 ID");
    auto dir=folder(thread);
    auto applied=dir/(key+".applied"),undone=dir/(key+".undone");
    bool active=fs::exists(applied);
    require(active!=fs::exists(undone),"快照不可用，请刷新会话");
    auto src=active?applied:undone,dst=active?undone:applied;
    auto x=load(src,key);
    // Audit only a committed snapshot. Do not return disk content on drift.
    if(op=="verify"){
        require(active,"变更已撤销");
        return JS_NewBool(c,read(x.path)==x.after);
    }
    if(op!="view"){
        require(op==(active?"undo":"redo"),"该操作已经执行，请刷新会话");
        install(x.path,active?x.after:x.before,active?x.before:x.after);
        require(rename(src.c_str(),dst.c_str())==0,"文件已变更，但快照状态写入失败，请核对磁盘");
        active=!active;
    }
    auto obj=details(c,x);
    JS_SetPropertyStr(c,obj,"applied",JS_NewBool(c,active));
    return obj;
}
}
