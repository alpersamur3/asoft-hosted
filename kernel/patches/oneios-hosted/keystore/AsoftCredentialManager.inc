
// ---- added by OneiOS (build_oneios_keystore.rs): AsoftCredentialManager.inc ----
// AppleCredentialManager in software, iOS only: the class libACM opens (type 0) and calls with one structure in, one out
// (selector 0). The commands are asoft::Credentials (AsoftPasscode.h). The service is made only in a guest that can have
// a passcode (asoft_passcode_service); elsewhere libACM finds none, as before.
#if !(defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX)
extern "C" uint64_t asoft_acm_open(void);
extern "C" void asoft_acm_close(uint64_t owner);
extern "C" IOReturn asoft_acm_command(uint64_t owner, IOExternalMethodArguments *args);

class AppleCredentialManagerUserClient final : public IOUserClient {
    OSDeclareDefaultStructors(AppleCredentialManagerUserClient)
    uint64_t fOwner;
public:
    bool start(IOService *provider) override {
        if (!IOUserClient::start(provider)) return false;
        fOwner = asoft_acm_open();
        return true;
    }
    IOReturn clientClose() override { asoft_acm_close(fOwner); terminate(); return kIOReturnSuccess; }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                            OSObject *, void *) override {
        return selector || !args ? kIOReturnUnsupported : asoft_acm_command(fOwner, args);
    }
};
OSDefineMetaClassAndStructors(AppleCredentialManagerUserClient, IOUserClient)

class AppleCredentialManager final : public IOService {
    OSDeclareDefaultStructors(AppleCredentialManager)
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        setName("AppleCredentialManager");
        setProperty("OneiOSSoftwareCredentialManager", true);
        registerService();
        return true;
    }
    IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out) override {
        if (!out) return kIOReturnBadArgument;
        *out = nullptr;
        if (type) return kIOReturnUnsupported;
        AppleCredentialManagerUserClient *client = new AppleCredentialManagerUserClient;
        if (!client) return kIOReturnNoMemory;
        if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) { client->release(); return kIOReturnError; }
        if (!client->start(this)) { client->detach(this); client->release(); return kIOReturnError; }
        *out = client;
        return kIOReturnSuccess;
    }
    IOReturn newUserClient(task_t task, void *security, UInt32 type, IOUserClient **out) override {
        return newUserClient(task, security, type, nullptr, out);
    }
};
OSDefineMetaClassAndStructors(AppleCredentialManager, IOService)
extern "C" IOService *asoft_credentials_allocate(void) { return new AppleCredentialManager; }
#endif
