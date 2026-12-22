#pragma once
// Browser-only, separate from the model's tool registry.
namespace explorer {
using std::string;
constexpr size_t limit=1024*1024;
static void check(bool ok,const char *why){
    if(!ok)throw std::runtime_error(why);
}
static bool visible(const string &s){
    return !s.empty() && s.front()!='.' && s!="node_modules" &&
           s.find_first_of("/\\\r\n")==string::npos && s.find('\0')==string::npos;
}
static fs::path resolve(const fs::path &base,const string &rel){
    fs::path p(rel);
    check(!p.has_root_path() && rel.size()<4096,"无效路径");
    auto result=base;
    for(const auto &part:p){
        check(visible(part.string())&&!part.has_root_path(),"仅可访问项目内的可见路径");
        result/=part;
        check(!fs::is_symlink(result),"不支持符号链接");
    }
    check(fs::weakly_canonical(result)==result,"路径已变化");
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
            check(out.size()<=limit,"结果过多，请缩小搜索范围");
        }
        return true;
    };
    if(op=="search"){
        check(!arg.empty()&&arg.size()<512,"请输入较短的文件名");
        fs::recursive_directory_iterator it(root,fs::directory_options::skip_permission_denied),end;
        for(;it!=end;++it){
            if(++count>50000){out+="!仅搜索前 50000 项";break;}
            if(!visit(*it))it.disable_recursion_pending();
        }
        return out;
    }
    auto p=resolve(root,arg);
    if(op=="list"){
        for(auto &entry:fs::directory_iterator(p))visit(entry);
        return out;
    }
    check(op=="read"&&fs::is_regular_file(p)&&fs::hard_link_count(p)==1,"文件不存在或不支持预览");
    check(fs::file_size(p)<=limit,"文件超过 1 MiB");
    std::ifstream file(p,std::ios::binary);
    out.resize(limit+1);
    file.read(out.data(),out.size());
    check(file.eof()&&!file.bad()&&size_t(file.gcount())<=limit,"文件不可读或过大");
    out.resize(file.gcount());
    check(out.find('\0')==string::npos,"二进制文件无法预览");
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
    check(pipe(fd)==0,"无法创建 Git 管道");
    auto pid=fork();
    if(!pid){
        setpgid(0,0);
        close(fd[0]);dup2(fd[1],1);close(fd[1]);
        int null=open("/dev/null",O_RDWR);dup2(null,0);dup2(null,2);
        if(chdir(root.c_str()))_exit(126);
        execve("/usr/bin/git",argv.data(),env);_exit(127);
    }
    close(fd[1]);
    if(pid<0){close(fd[0]);throw std::runtime_error("无法启动 Git");}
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
    check(done,"Git 超时或输出超过 4 MiB");
    check(WIFEXITED(status)&&(WEXITSTATUS(status)==0||(missing&&WEXITSTATUS(status)==1)),
          "Git 读取失败，请检查 /usr/bin/git 和仓库配置");
    return out;
}
#endif
static string inspectGit(const fs::path &root,const string &op,const string &arg){
#ifdef _WIN32
    throw std::runtime_error("此独立版暂未接入 Windows Git");
#else
    auto meta=root/".git";
    check(!fs::is_symlink(meta)&&(fs::is_directory(meta)||fs::is_regular_file(meta)),"请打开 Git 仓库根目录");
    check(git(root,{"rev-parse","--show-toplevel"})==root.string()+"\n","工作树与当前项目不一致");
    check(git(root,{"config","--get-regexp","^filter\\..*\\.(clean|process|smudge)$"},true).empty(),
          "仓库配置了外部过滤器，已暂停 Git 预览");
    if(op=="status")return git(root,{"status","--porcelain=v1","--branch","--no-renames","-z","-uall","--ignore-submodules=all"});
    check(op=="staged"||op=="unstaged"||op=="stats","未知操作");
    std::vector<string> args={"diff","--no-ext-diff","--no-textconv","--no-renames","--ignore-submodules=all"};
    if(op=="stats"){
        args.insert(args.end(),{"--numstat","-z"});
        auto work=git(root,args);
        args.push_back("--cached");
        return work+char(0)+git(root,args);
    }
    check(!arg.empty(),"请选择文件");
    resolve(root,arg);
    if(op=="staged")args.push_back("--cached");
    args.insert(args.end(),{"--",arg});
    return git(root,args);
#endif
}
}
