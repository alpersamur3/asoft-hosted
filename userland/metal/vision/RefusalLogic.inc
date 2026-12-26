// Why a command buffer was refused: the distinct reasons of one process and the rows that say them (the plain part, host tested).
// Rows (at most 46 characters after "native-metal: "):
//   rf<k> n<count> t<ms>[ k]   reason k (0..11), how often, the last time on the frame trace's clock; k: only the call was dropped
//   rf<k>.<j> <text>           the reason, its first 200 characters
//   rfn<k>.<j> <names>         a skipped pipeline's vertex and fragment functions, samples and color 0 format (kit 65)
//   rfL<k> <label>             the command buffer's label, where it has one
//   rfx n<count>               refusals with a reason past the first 12
#include <stdint.h>
#include <stdio.h>
#include <string>
#include <vector>

namespace asoft_rf {
constexpr int kKinds=12;
constexpr size_t kText=200,kPart=39,kNames=117;
struct Kind {std::string text,names;uint32_t n=0,said=0;};
struct Table {
 Kind kind[kKinds];int used=0;uint32_t other=0;
 static bool twice(uint32_t n) {return n && !(n&(n-1));}
 std::vector<std::string> note(const char *why,const char *label,uint32_t ms,bool kept,const char *names=nullptr) {
  std::string text=why && *why?why:"-";
  if(text.size()>kText)text.resize(kText);
  for(char &c:text)if((unsigned char)c<32)c=' ';
  std::string who=names?names:"";
  if(who.size()>kNames)who.resize(kNames);
  std::vector<std::string> out;
  int k=0;
  while(k<used && (kind[k].text!=text || kind[k].names!=who))k++;
  if(k==used) {
   if(used==kKinds){other++;if(twice(other))out.push_back("rfx n"+std::to_string(other));return out;}
   kind[used].text=text;kind[used++].names=who;
  }
  Kind &e=kind[k];
  e.n++;
  // Said at the 1st, 2nd, 4th, 8th ... time and once 5 s have passed; the text again at the 1st, 16th and 256th (a row can be lost).
  if(!twice(e.n) && ms-e.said<5000)return out;
  e.said=ms;
  char row[64];
  snprintf(row,sizeof row,"rf%d n%u t%u%s",k,e.n,ms,kept?" k":"");
  out.push_back(row);
  if(e.n==1 || e.n==16 || e.n==256) {
   for(size_t at=0,j=0;at<text.size();at+=kPart,j++) {
    snprintf(row,sizeof row,"rf%d.%zu %s",k,j,text.substr(at,kPart).c_str());
    out.push_back(row);
   }
   for(size_t at=0,j=0;at<who.size();at+=kPart,j++) {
    snprintf(row,sizeof row,"rfn%d.%zu %s",k,j,who.substr(at,kPart).c_str());
    out.push_back(row);
   }
   if(label && *label) {
    snprintf(row,sizeof row,"rfL%d %.40s",k,label);
    out.push_back(row);
   }
  }
  return out;
 }
};
}
