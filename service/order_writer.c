#include "ipc.h"
#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include <sys/wait.h>
#include <time.h>
void publish(Event e){if(mq_send(queue,(char*)&e,sizeof e,0)<0)perror("order event dropped");}
pid_t writer_start(const char *path){FILE *f=fopen(path,"w");if(!f)return -1;pid_t p=fork();if(p!=0){fclose(f);return p;}Event e;struct timespec delay={0,1000000};int failed=0;for(;;){ssize_t n=mq_receive(queue,(char*)&e,sizeof e,NULL);if(n<0){if(errno==EAGAIN){nanosleep(&delay,NULL);continue;}if(errno==EINTR)continue;failed=1;break;}if(!e.id)break;if(fprintf(f,"%s %u %u\n",e.cancel?"CANCEL":"BOOK",e.id,e.account)<0||fflush(f)<0)failed=1;}if(fclose(f))failed=1;_exit(failed);}
int writer_stop(pid_t p){if(p<=0)return -1;Event e={0};struct timespec d={0,10000000};int status;for(int i=0;i<500;i++){if(waitpid(p,&status,WNOHANG)!=0)return -1;if(mq_send(queue,(char*)&e,sizeof e,0)==0){for(int j=0;j<500;j++){pid_t r=waitpid(p,&status,WNOHANG);if(r==p)return WIFEXITED(status)&&WEXITSTATUS(status)==0?0:-1;if(r<0)return -1;nanosleep(&d,NULL);}return -1;}if(errno!=EAGAIN&&errno!=EINTR)return -1;nanosleep(&d,NULL);}return -1;}
