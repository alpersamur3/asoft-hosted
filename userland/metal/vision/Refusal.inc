// The reason of every refused command buffer, in every process, always on: -refuse: and -error keep the text in the guest's own log only,
// and backboardd's row filter dropped "command buffer refused", so a lost frame had no reason in the phone's log (kit 62/63: link buffers
// with status Error and nothing saying why). The rows are RefusalLogic.inc's; they go to the problem hook directly, not through
// noteProblem, which drops a line like the one before it.
// asoft-refuse-keep=1 (off by default, for an A/B): a refusal that is no Vulkan or device failure drops only the refused call, and the
// command buffer is submitted with the rest. A refused commit is not kept.
static void visionRefusalRows(const char *why,const char *label,bool kept,const char *names=nullptr) {
 static std::mutex lock;static asoft_rf::Table table;
 std::vector<std::string> rows;
 {std::lock_guard<std::mutex> g(lock);rows=table.note(why,label,ftMs(),kept,names);}
 if(rows.empty())return;
 std::lock_guard<std::mutex> g(gProblemLock);
 if(!native_bridge_metal_problem_hook)return;
 for(const std::string &row:rows)native_bridge_metal_problem_hook(("native-metal: "+row).c_str());
}
static bool visionRefusal(NSString *what,NSString *label) {
 const bool kept=visionOn("refuse-keep") && visionPassSwallows(what) && ![what hasPrefix:@"commit: "] && ![what hasSuffix:@" after commit"];
 visionRefusalRows(what.UTF8String,label.UTF8String,kept);
 return kept;
}
// kit 65: a pipeline whose content for the pass is not made (the runtime has set its draws to be skipped, bridge) costs those draws and
// not the command buffer. True for that case only: a Vulkan or device failure stays a refusal.
static bool visionPipelineSkipped(NSString *why,NSString *names,NSString *label) {
 if(![why containsString:@"made no pipeline"] && ![why containsString:@"is not built"])return false;
 visionRefusalRows(why.UTF8String,label.UTF8String,true,names.UTF8String);
 visionNullSkip();
 return true;
}
// kit 68: endEncoding of an ended encoder. Nothing is refused (Metal without validation does no harm either); the rows say it happened.
static void visionEndedAgain(NSString *label) {visionRefusalRows("endEncoding twice: the second is ignored",label.UTF8String,true);}
// A command buffer that was submitted and that the runtime ended with an error.
static void visionRefusalEnded(NmbCommandBuffer *handle) {
 if(!handle || (MTLCommandBufferStatus)nmb_command_buffer_status(handle)!=MTLCommandBufferStatusError)return;
 char text[512]={},why[600];nmb_command_buffer_error(handle,text,sizeof text);
 snprintf(why,sizeof why,"gpu c%llu %s",(unsigned long long)nmb_command_buffer_metal_error_code(handle),text);
 visionRefusalRows(why,nullptr,false);
}
