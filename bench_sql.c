/* bench_sql.c — the same SQL through HDGL-SQL v0.4 and the SQLite C API.  `make bench-sql` (needs libsqlite3-dev)
 * Two lanes on each side: SQL text every call (hdgl_exec / sqlite3_exec) and prepared statements
 * (hdgl_prepare+bind+run / sqlite3_prepare_v2+bind+step). */
#define _POSIX_C_SOURCE 200809L
#include "hdgl_sql.h"
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec/1e9;}
static int nop(void*u,int n,char**v,char**c){(void)u;(void)n;(void)v;(void)c;return 0;}
#define NU 100000
#define NP 300000
static const char *cities[]={"oslo","rome","lima","kyiv","pune"};
static const char *Q_PK="SELECT name, age FROM users WHERE id = ?", *Q_UP="UPDATE users SET age = age + 1 WHERE id = ?",
  *Q_SCAN="SELECT COUNT(*), AVG(age) FROM users WHERE age > ? AND city = ?",
  *Q_JOIN="SELECT u.city, COUNT(*), AVG(p.score) FROM posts p JOIN users u ON u.id = p.owner GROUP BY u.city";

/* ---------- HDGL ---------- */
static void hx(hdgl_db*d,const char*s){char*e=0;if(hdgl_exec(d,s,nop,0,&e)){fprintf(stderr,"hdgl: %s\n",e);exit(1);}}
static void hdgl_side(void){
  hdgl_db*d; hdgl_open("/tmp/bench_hdgl","bench-secret",&d); char*buf=malloc(1<<20); double t; srand(7);
  hx(d,"CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT, age INTEGER, city TEXT)");
  hx(d,"CREATE TABLE posts (id INTEGER PRIMARY KEY, owner INTEGER REFERENCES users, score REAL)");
  t=now();
  for(int i=0;i<NU;i+=100){int l=sprintf(buf,"INSERT INTO users (id,name,age,city) VALUES ");for(int k=0;k<100;k++)l+=sprintf(buf+l,"%s(%d,'user%d',%d,'%s')",k?",":"",i+k+1,i+k+1,18+rand()%60,cities[rand()%5]);hx(d,buf);}
  for(int i=0;i<NP;i+=100){int l=sprintf(buf,"INSERT INTO posts (id,owner,score) VALUES ");for(int k=0;k<100;k++)l+=sprintf(buf+l,"%s(%d,%d,%d.5)",k?",":"",i+k+1,1+rand()%NU,rand()%100);hx(d,buf);}
  double ti=now()-t;
  hdgl_stmt *pk,*up,*sc,*jn; hdgl_prepare(d,Q_PK,&pk,0); hdgl_prepare(d,Q_UP,&up,0); hdgl_prepare(d,Q_SCAN,&sc,0); hdgl_prepare(d,Q_JOIN,&jn,0);
  int Q=200000; t=now(); for(int i=0;i<Q;i++){sprintf(buf,"SELECT name, age FROM users WHERE id = %d",1+rand()%NU);hx(d,buf);} double tpt=Q/(now()-t);
  t=now(); for(int i=0;i<Q;i++){hdgl_bind_int(pk,1,1+rand()%NU);hdgl_run(pk,nop,0,0);} double tpp=Q/(now()-t);
  int U=50000; t=now(); for(int i=0;i<U;i++){hdgl_bind_int(up,1,1+rand()%NU);hdgl_run(up,0,0,0);} double tup=U/(now()-t);
  hdgl_bind_int(sc,1,30); hdgl_bind_text(sc,2,"rome",-1); hdgl_run(sc,nop,0,0);
  t=now(); for(int i=0;i<20;i++) hdgl_run(sc,nop,0,0); double ts=(now()-t)/20*1000;
  hdgl_run(jn,nop,0,0); t=now(); for(int i=0;i<5;i++) hdgl_run(jn,nop,0,0); double tj=(now()-t)/5*1000;
  t=now(); for(int i=0;i<200;i++){hdgl_bind_int(up,1,1+rand()%NU);hdgl_run(up,0,0,0);hdgl_run(sc,nop,0,0);} double tm=(now()-t)/200*1000;
  printf("HDGL-SQL insert %7.0f rows/s | pk select text %7.0f q/s, prepared %8.0f q/s | pk update %7.0f q/s | scan+agg %6.1f ms | join+group %6.1f ms | update+scan %5.2f ms\n",(NU+NP)/ti,tpt,tpp,tup,ts,tj,tm);
  hdgl_finalize(pk);hdgl_finalize(up);hdgl_finalize(sc);hdgl_finalize(jn);hdgl_close(d);free(buf);
}
/* ---------- SQLite ---------- */
static void sx(sqlite3*d,const char*s){char*e=0;if(sqlite3_exec(d,s,nop,0,&e)){fprintf(stderr,"sqlite: %s\n",e);exit(1);}}
static void drain(sqlite3_stmt*p){while(sqlite3_step(p)==SQLITE_ROW){} sqlite3_reset(p);}
static void sqlite_side(void){
  sqlite3*d; sqlite3_open("/tmp/bench_sqlite.db",&d); sx(d,"PRAGMA journal_mode=WAL;PRAGMA synchronous=NORMAL;PRAGMA cache_size=-65536;");
  char*buf=malloc(1<<20); double t; srand(7);
  sx(d,"CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT, age INTEGER, city TEXT)");
  sx(d,"CREATE TABLE posts (id INTEGER PRIMARY KEY, owner INTEGER REFERENCES users, score REAL)");
  t=now();
  for(int i=0;i<NU;i+=100){int l=sprintf(buf,"INSERT INTO users (id,name,age,city) VALUES ");for(int k=0;k<100;k++)l+=sprintf(buf+l,"%s(%d,'user%d',%d,'%s')",k?",":"",i+k+1,i+k+1,18+rand()%60,cities[rand()%5]);sx(d,buf);}
  for(int i=0;i<NP;i+=100){int l=sprintf(buf,"INSERT INTO posts (id,owner,score) VALUES ");for(int k=0;k<100;k++)l+=sprintf(buf+l,"%s(%d,%d,%d.5)",k?",":"",i+k+1,1+rand()%NU,rand()%100);sx(d,buf);}
  double ti=now()-t;
  sqlite3_stmt *pk,*up,*sc,*jn; sqlite3_prepare_v2(d,Q_PK,-1,&pk,0); sqlite3_prepare_v2(d,Q_UP,-1,&up,0); sqlite3_prepare_v2(d,Q_SCAN,-1,&sc,0); sqlite3_prepare_v2(d,Q_JOIN,-1,&jn,0);
  int Q=200000; t=now(); for(int i=0;i<Q;i++){sprintf(buf,"SELECT name, age FROM users WHERE id = %d",1+rand()%NU);sx(d,buf);} double tpt=Q/(now()-t);
  t=now(); for(int i=0;i<Q;i++){sqlite3_bind_int(pk,1,1+rand()%NU);drain(pk);} double tpp=Q/(now()-t);
  int U=50000; t=now(); for(int i=0;i<U;i++){sqlite3_bind_int(up,1,1+rand()%NU);drain(up);} double tup=U/(now()-t);
  sqlite3_bind_int(sc,1,30); sqlite3_bind_text(sc,2,"rome",-1,SQLITE_STATIC); drain(sc);
  t=now(); for(int i=0;i<20;i++) drain(sc); double ts=(now()-t)/20*1000;
  drain(jn); t=now(); for(int i=0;i<5;i++) drain(jn); double tj=(now()-t)/5*1000;
  t=now(); for(int i=0;i<200;i++){sqlite3_bind_int(up,1,1+rand()%NU);drain(up);drain(sc);} double tm=(now()-t)/200*1000;
  printf("SQLite   insert %7.0f rows/s | pk select text %7.0f q/s, prepared %8.0f q/s | pk update %7.0f q/s | scan+agg %6.1f ms | join+group %6.1f ms | update+scan %5.2f ms\n",(NU+NP)/ti,tpt,tpp,tup,ts,tj,tm);
  sqlite3_finalize(pk);sqlite3_finalize(up);sqlite3_finalize(sc);sqlite3_finalize(jn);sqlite3_close(d);free(buf);
}
int main(void){
  if (system("rm -rf /tmp/bench_hdgl /tmp/bench_sqlite.db*")) {}
  setenv("HDGL_QUIET","1",1);
  hdgl_side(); sqlite_side();
  printf("SQLite %s (WAL, synchronous=NORMAL, 64 MB cache)\n", sqlite3_libversion());
  return 0;
}
