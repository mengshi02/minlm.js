#pragma once
#ifndef _WIN32
#include <sys/file.h>
#include <sys/stat.h>
#include <fcntl.h>
#else
#include <share.h>
#include <sys/stat.h>
#endif

// One append-only log per thread. Never interpret a client ID as a path.
namespace history {
static fs::path dir;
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
