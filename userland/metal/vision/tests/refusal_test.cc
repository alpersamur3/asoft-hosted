// Host test of RefusalLogic.inc.
#include "../RefusalLogic.inc"
#include <cassert>
#include <cstdio>
#include <cstring>

int main() {
 asoft_rf::Table t;
 const std::string why=std::string("setRenderPipelineState: a reason that is longer than one row can hold, and longer than the two hundred characters kept of it, so that its end is cut off: ")+std::string(120,'x');
 auto rows=t.note(why.c_str(),"link",1000,false);
 assert(rows.size()==8 && rows[0]=="rf0 n1 t1000" && rows[7]=="rfL0 link");
 std::string text;
 for(int i=1;i<7;i++)text+=rows[i].substr(6);
 assert(text==why.substr(0,200));
 for(const auto &row:rows)assert(row.size()<=46);
 assert(t.note(why.c_str(),"link",1001,false).size()==1);   // the 2nd time: the head alone
 assert(t.note(why.c_str(),"link",1002,false).empty());     // the 3rd: nothing
 assert(t.note(why.c_str(),"link",7000,true).front()=="rf0 n4 t7000 k");
 assert(t.note("nil blit texture",nullptr,7001,false).front()=="rf1 n1 t7001");
 for(int i=2;i<12;i++)assert(!t.note(("r"+std::to_string(i)).c_str(),"",7002,false).empty());
 assert(t.note("one more","",7003,false).front()=="rfx n1");
 // kit 65: a skipped pipeline's functions, and two pipelines with one reason are two kinds
 asoft_rf::Table p;
 const char *who="v=vsUnlit f=fsSFBStencilBreakthrough s4 c115";
 rows=p.note("no","",1000,true,who);
 assert(rows.size()==4 && rows[0]=="rf0 n1 t1000 k" && rows[1]=="rf0.0 no");
 assert(rows[2].substr(0,7)=="rfn0.0 " && rows[2].substr(7)+rows[3].substr(7)==who);
 for(const auto &row:rows)assert(row.size()<=46);
 assert(p.note("no","",1001,true,"v=a f=b s1 c81").front()=="rf1 n1 t1001 k");
 puts("refusal_test ok");
 return 0;
}
