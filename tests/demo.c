#include "ipc.h"
#include "ticket.h"
#include <assert.h>
#include <unistd.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
static void round_test(int n,int same){int f[2];assert(pipe(f)==0);for(int i=0;i<n;i++){pid_t p=fork();assert(p>=0);if(!p){close(f[1]);char c;if(read(f[0],&c,1)<0)_exit(99);uint32_t id;_exit(ticket_book(same?999:i+1,1,&id));}}close(f[0]);close(f[1]);int ok=0,sold=0,dup=0;for(int i=0;i<n;i++){int s;assert(wait(&s)>0&&WIFEXITED(s));switch(WEXITSTATUS(s)){case T_OK:ok++;break;case T_SOLD_OUT:sold++;break;case T_ALREADY_BOOKED:dup++;break;default:abort();}}printf("success=%d sold_out=%d duplicate=%d\n",ok,sold,dup);assert(ok==(same?1:50));assert(sold==(same?0:50));assert(dup==(same?n-1:0));}
int main(void){assert(ipc_init()==0);pid_t w=writer_start("orders.log");assert(w>0);round_test(100,0);unsigned n;assert(ticket_query(1,&n)==T_OK&&n==0);uint32_t id;assert(ticket_order(1,1,&id)==T_OK);assert(ticket_cancel(2,id)==T_NOT_OWNER);assert(ticket_cancel(1,id)==T_OK);assert(ticket_cancel(1,id)==T_NOT_OWNER);round_test(10,1);assert(ticket_query(1,&n)==T_OK&&n==0);unsigned active=0;for(unsigned i=0;i<shared->count;i++)active+=shared->orders[i].active;assert(active+n==STOCK);printf("remaining=%u active=%u invariant=PASS\n",n,active);assert(writer_stop(w)==0);ipc_cleanup();return 0;}
