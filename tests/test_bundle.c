// Loads the finished bundle the way Core Audio does.
#include <CoreAudio/AudioServerPlugIn.h>

#include "test.h"

int main(int argc, char **argv) {
    CHECK(argc == 2);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)argv[1], (CFIndex)strlen(argv[1]), true);
    CFPlugInRef plugin = CFPlugInCreate(NULL, url);
    CHECK(plugin);
    CFArrayRef factories = CFPlugInFindFactoriesForPlugInTypeInPlugIn(kAudioServerPlugInTypeUUID, plugin);
    CHECK(factories && CFArrayGetCount(factories) == 1);
    IUnknownVTbl **unknown = CFPlugInInstanceCreate(NULL, CFArrayGetValueAtIndex(factories, 0), kAudioServerPlugInTypeUUID);
    CHECK(unknown);
    AudioServerPlugInDriverRef driver = NULL;
    CHECK((*unknown)->QueryInterface(unknown, CFUUIDGetUUIDBytes(kAudioServerPlugInDriverInterfaceUUID), (void **)&driver) == S_OK);
    // Not initialised: that would look for an installed helper.
    AudioObjectPropertyAddress a = {kAudioObjectPropertyClass, kAudioObjectPropertyScopeGlobal, 0};
    AudioClassID cls = 0;
    UInt32 size = 0;
    CHECK((*driver)->GetPropertyData(driver, 1, 0, &a, 0, NULL, 4, &size, &cls) == noErr && cls == kAudioPlugInClassID);
    puts("  loads and answers");
    return 0;
}
