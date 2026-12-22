#pragma once
#include <mutex>
#include <chrono>
#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#endif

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
    bool exited=false, truncated=false;
    for(;;){
        char buf[4096];
        auto n=read(fd[0],buf,sizeof buf);
        if(n>0){
            auto take=std::min<size_t>(n,4096-out.size());
            out.append(buf,take);
            truncated|=take<size_t(n);
        }
        if(!exited) exited=waitpid(pid,&status,WNOHANG)==pid;
        if(exited && n<=0) break;
        if(steady_clock::now()>=heartbeat){
            const std::string msg=R"({"event":"progress","message":"命令持续运行中，尚未验证就绪 · Esc 停止"})" "\n";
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
    return "exit "+std::to_string(code)+"\n"+out+(truncated?"\n[truncated]":"");
}

#include "changes.h"
#endif
