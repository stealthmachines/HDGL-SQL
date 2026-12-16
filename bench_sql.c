/* bench_sql.c — the same SQL through HDGL-SQL v0.3 and the SQLite C API.  `make bench-sql` (needs libsqlite3-dev) */
#define _POSIX_C_SOURCE 200809L
#include "hdgl_sql.h"
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec/1e9;}
static int nop(void*u,int n,char**v,char**c){(void)u;(void)n;(void)v;(void)c;return 0;}
typedef int (*execfn)(void*,const char*);
static int hx(void*d,const char*s){char*e=0;int r=hdgl_exec(d,s,nop,0,&e);if(r){fprintf(stderr,"hdgl: %s\n%s\n",e,s);exit(1);}return r;}
static int sx(void*d,const char*s){char*e=0;int r=sqlite3_exec(d,s,nop,0,&e);if(r){fprintf(stderr,"sqlite: %s\n",e);exit(1);}return r;}
#define NU 100000
#define NP 300000
static void run(const char*name,void*d,execfn ex){
  char *buf=malloc(1<<20); double t; srand(7);
  ex(d,"CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT, age INTEGER, city TEXT)");
  ex(d,"CREATE TABLE posts (id INTEGER PRIMARY KEY, owner INTEGER REFERENCES users, score REAL)");
  const char*cities[]={"oslo","rome","lima","kyiv","pune"};
  t=now();
  for(int i=0;i<NU;i+=100){int l=sprintf(buf,"INSERT INTO users (id,name,age,city) VALUES ");for(int k=0;k<100;k++)l+=sprintf(buf+l,"%s(%d,'user%d',%d,'%s')",k?",":"",i+k+1,i+k+1,18+rand()%60,cities[rand()%5]);ex(d,buf);}
  for(int i=0;i<NP;i+=100){int l=sprintf(buf,"INSERT INTO posts (id,owner,score) VALUES ");for(int k=0;k<100;k++)l+=sprintf(buf+l,"%s(%d,%d,%d.5)",k?",":"",i+k+1,1+rand()%NU,rand()%100);ex(d,buf);}
  double ti=now()-t;
  int Q=200000; t=now(); for(int i=0;i<Q;i++){sprintf(buf,"SELECT name, age FROM users WHERE id = %d",1+rand()%NU);ex(d,buf);} double tp=now()-t;
  int S=20; t=now(); for(int i=0;i<S;i++) ex(d,"SELECT COUNT(*), AVG(age) FROM users WHERE age > 30 AND city = 'rome'"); double ts=now()-t;
  int J=5; t=now(); for(int i=0;i<J;i++) ex(d,"SELECT u.city, COUNT(*), AVG(p.score) FROM posts p JOIN users u ON u.id = p.owner GROUP BY u.city"); double tj=now()-t;
  int U=20000; t=now(); for(int i=0;i<U;i++){sprintf(buf,"UPDATE users SET age = age + 1 WHERE id = %d",1+rand()%NU);ex(d,buf);} double tu=now()-t;
  printf("%-8s insert %8.0f rows/s | pk select %8.0f q/s | filtered scan+agg (100k rows) %7.1f ms | join+group (300k x pk) %7.1f ms | pk update %7.0f q/s\n",
    name,(NU+NP)/ti,Q/tp,ts/S*1000,tj/J*1000,U/tu);
  free(buf);
}
int main(void){
  if (system("rm -rf /tmp/bench_hdgl /tmp/bench_sqlite.db*")) {} setenv("HDGL_QUIET","1",1);
  hdgl_db*h; hdgl_open("/tmp/bench_hdgl","bench-secret",&h); run("HDGL-SQL",h,hx); hdgl_close(h);
  sqlite3*s; sqlite3_open("/tmp/bench_sqlite.db",&s); sqlite3_exec(s,"PRAGMA journal_mode=WAL;PRAGMA synchronous=NORMAL;PRAGMA cache_size=-65536;",0,0,0);
  run("SQLite",s,sx); sqlite3_close(s);
  printf("SQLite %s\n", sqlite3_libversion());
}
