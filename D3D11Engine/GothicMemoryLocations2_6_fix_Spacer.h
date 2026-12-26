#pragma once

/** Holds all memorylocations for the selected game */
struct GothicMemoryLocations {
    struct Functions {
        static const unsigned int Alg_Rotation3DNRad = 0x006A3A40;
        static const unsigned int vidGetFPSRate = 0x0068AD40;
        //static const unsigned int HandledWinMain = 0x00502ED0XXX;
        //static const unsigned int ExitGameFunc = 0x00425F30;
        static const unsigned int zCExceptionHandler_UnhandledExceptionFilter = 0x00655A10;
    };

    struct zCQuadMark {
        static const unsigned int Constructor = 0x0075B830;
        static const unsigned int Destructor = 0x0075BA50;
        static const unsigned int CreateQuadMark = 0x0075CEF0;
        static const unsigned int ProcessAniTracker = 0;   // unknown in the Spacer: quad marks don't animate
        static const unsigned int Offset_QuadMesh = 0x34;
        static const unsigned int Offset_Material = 0x3C;
        static const unsigned int Offset_ConnectedVob = 0x38;
        static const unsigned int Offset_DontRepositionConnectedVob = 0x48;
        static const unsigned int Offset_AlphaFadeSpeed = 0x44;
        static const unsigned int Offset_AniTrackerNum = 0x54;   // quadMarkAniTracker (zCArray at 0x4C).NumInArray
    };

    struct zCPolyStrip {
        static const unsigned int Offset_PolyList = 0x3C;
        static const unsigned int Offset_NumPolys = 0x40;
    };

    struct zCThread {
        static const unsigned int SuspendThread = 0x00784070;
        static const unsigned int Offset_SuspendCount = 0x0C;
    };

    struct zCActiveSnd {
        static const unsigned int AutoCalcObstruction = 0x006868A0;
    };

    struct zCBinkPlayer {
        static const unsigned int GetPixelFormat = 0x005FB240;
        static const unsigned int OpenVideo = 0x005F8C50;
        static const unsigned int Offset_VideoHandle = 0x30;
    };

    struct zCMenu {
        static const unsigned int GetActive = 0; // not located in this binary
        static const unsigned int Offset_Name = 0xC28; // zSTRING
    };

    struct CGameManager {
        static const unsigned int ExitGame = 0x004899E0;
        static const unsigned int Done = 0x0; // the Spacer has no game manager exit path to hook
        static const unsigned int IntroduceChapter = 0x0;
        static const unsigned int ChapterPending = 0x0;
        static const unsigned int RunLoopSysEventCallSite = 0x0;
        static const unsigned int ApplySettingsTexMaxSizeCheck = 0x0;
        static const unsigned int ApplySettingsTexMaxSizeSkip = 0x0;
    };

    struct zCOption {
        static const unsigned int ReadInt = 0x0061C4F0;
        static const unsigned int ReadBool = 0x0061C2C0;
        static const unsigned int ReadDWORD = 0x0061C650;
        static const unsigned int ReadReal = 0;
        static const unsigned int Offset_CommandLine = 0x284;
    };

    struct zCRndD3D {
        static const unsigned int VidSetScreenMode = 0x007E1260;
        static const unsigned int DrawLineZ = 0x007D61C0;
        static const unsigned int Vid_GetGammaCorrection = 0x007E1CD0;

        static const unsigned int Offset_RenderState = 0x38;
        static const unsigned int Offset_BoundTexture = 0x82E50;
    };

    struct zERROR {
        // Start/End for problematic SendMessage-Broadcast which causes the game to conflict with other applications
        //static const unsigned int BroadcastStart = 0x0044C5D5;
        //static const unsigned int BroadcastEnd = 0x0044C5E4;
    };

    struct oCGame {
        static const unsigned int EnterWorld = 0x00533E10;
        static const unsigned int TestKeys = 0x00557180;
        static const unsigned int Var_Player = 0x009A81DC;
        static const unsigned int Offset_GameView = 0x30;
    };

    struct oCNPC {
        static const unsigned int ResetPos = 0x004F4F20;
        static const unsigned int InitModel = 0x00592330;
        static const unsigned int Enable = 0x0059FBF0;
        static const unsigned int Disable = 0x0059F8D0;
        static const unsigned int IsAPlayer = 0x0059C450;
        static const unsigned int GetInvSlot_zString = 0;
    };

    struct zCView {
        static const unsigned int SetMode = 0x008186D0;
        static const unsigned int REPL_SetMode_ModechangeStart = SetMode + 0x29;
        static const unsigned int REPL_SetMode_ModechangeEnd = SetMode + 0x38;
        static const unsigned int PrintTimed = 0x00814640;
    };

    struct zCObject {
        //static const unsigned int Release = 0x0040C310;
        static const unsigned int GetObjectName = 0x00734DC0;
        static const unsigned int VTBL_ScalarDestructor = 0x12 / 4;
    };

    struct zCSkyController_Outdoor {
        static const unsigned int OBJ_ActivezCSkyController = 0x00B186AC;

        // Not determined for Spacer.exe. 0 means unknown, and HasDerivedRenderSkyPre() then answers false.
        static const unsigned int RenderSkyPre = 0;

        static const unsigned int Offset_Sun = 0x5F4; // First of the two planets
        // zCSkyPlanet planets[2] — [0] sun, [1] moon. Same member layout as the retail 2.6fix build.
        static const unsigned int Offset_Planets = 0x5F4;
        static const unsigned int Offset_ResultFogScale = 0x574;
        static const unsigned int Offset_MasterTime = 0x80;
        // float dayCounter (zCSkyControler_Outdoor::dayCounter), 0 = unknown offset
        static const unsigned int Offset_DayCounter = 0;
        static const unsigned int Offset_MasterState = 0x88;
        static const unsigned int Offset_SkyLayer1 = 0x5A8;
        static const unsigned int Offset_SkyLayer2 = 0x5C4;
        static const unsigned int Offset_SkyLayerState = 0x5A0;
        static const unsigned int Offset_SkyLayerState0 = 0x120;
        static const unsigned int Offset_SkyLayerState1 = 0x124;
        static const unsigned int Offset_OverrideColor = 0x558;
        static const unsigned int Offset_OverrideFlag = 0x564;
        // zCOLOR resultFogColor — same class layout as the retail 2.6fix build (see Offset_Planets above).
        static const unsigned int Offset_Color = 0x594;
        static const unsigned int Interpolate = 0; // not determined for Spacer.exe
        static const unsigned int Offset_InitDone = 0x7C;
        static const unsigned int Init = 0; // not determined for Spacer.exe

        static const unsigned int SetCameraLocationHint = 0x00526860;

        static const unsigned int Offset_WeatherType = 0x30;
        static const unsigned int LOC_ProcessRainFXNOPStart = 0x00775E3F;
        static const unsigned int LOC_ProcessRainFXNOPEnd = 0x00775F06;

        static const unsigned int ProcessRainFX = 0x00775C20;
        static const unsigned int Offset_OutdoorRainFXWeight = 0x69C;
    };

    struct zCSkyController {
        static const unsigned int VTBL_RenderSkyPre = 27; //0x6C / 4
        static const unsigned int VTBL_RenderSkyPost = (0x78 / 4);
        static const unsigned int ClearBackground = 0;
        static const unsigned int ADDR_HintLightning = 0; // no zrenderMan.hintLightning in this build
        // zCSkyControler_Mid, the shared base of the indoor and outdoor controller
        static const unsigned int GetUnderwaterFX = 0x0076AE40;
    };

    struct zCParticleEmitter {
        static const unsigned int Offset_VisTexture = 0x318;
        static const unsigned int Offset_VisAlignment = 0x31C;
        static const unsigned int Offset_VisAlphaBlendFunc = 0x340;
        static const unsigned int Offset_AlphaDist = 0x35C;
        static const unsigned int Offset_VisAlphaStart = 0x1F0;
        static const unsigned int Offset_VisTexAniIsLooping = 0x198;
        static const unsigned int Offset_VisIsQuadPoly = 0x190;

    };

    struct zCMesh {
        static const unsigned int Offset_Polygons = 0x44;
        static const unsigned int Offset_NumPolygons = 0x34;
    };

    struct zCParticleFX {
        static const unsigned int Offset_FirstParticle = 0x34;
        static const unsigned int Offset_TimeScale = 0x8C;
        static const unsigned int Offset_LocalFrameTimeF = 0x90; // Offset_TimeScale + 4
        static const unsigned int Offset_PrivateTotalTime = 0x84; // Offset_TimeScale - 8
        static const unsigned int Offset_Emitters = 0x54;
        static const unsigned int Offset_LastTimeRendered = 0x88;

        static const unsigned int Offset_ConnectedVob = 0x70;
        static const unsigned int UpdateParticle = 0x0073A3F0;
        static const unsigned int OBJ_s_pfxList = 0x009BFA34;
        static const unsigned int OBJ_s_partMeshQuad = 0x009BFA50;
        static const unsigned int CreateParticlesUpdateDependencies = 0x0073A130;
        static const unsigned int SetVisualUsedBy = 0x00738B70;
        static const unsigned int GetNumParticlesThisFrame = 0x0073C980;
        static const unsigned int UpdateParticleFX = 0x0073A050;
        static const unsigned int CheckDependentEmitter = 0x0073CB20;

        static const unsigned int Offset_PrevPFX = 0x80; // PrivateTotalTime - 4
        static const unsigned int Offset_NextPFX = 0x7C; // PrivateTotalTime - 8
        static const unsigned int Destructor = 0x00737FD0;
    };

    struct zCStaticPfxList {
        static const unsigned int TouchPFX = 0x00738220;
    };

    struct zCInput {
        static const unsigned int GetDeviceEnabled = 0x00662460;
        static const unsigned int SetDeviceEnabled = 0x00662400;
    };

    struct zCInput_Win32 {
        static const unsigned int GetKey = 0;
        static const unsigned int ProcessInputEvents = 0;
    };

    struct GlobalObjects {
        static const unsigned int zCResourceManager = 0x00B18550;
        static const unsigned int zCCamera = 0x009BDDF4;
        static const unsigned int oCGame = 0x009A63DC;
        static const unsigned int zCTimer = 0x00B18DF8;
        static const unsigned int s_globFreePart = 0x009BFA48;
        //static const unsigned int DInput7DeviceMouse = 0x008D1D70;
        //static const unsigned int DInput7DeviceKeyboard = 0x008D1D64;
        static const unsigned int zCInput = 0x009B74A5;
        static const unsigned int zCOption = 0x009B4350;
        //static const unsigned int zCParser = 0xAB40C0;
        static const unsigned int zRenderer = 0x00AF9728;
        static const unsigned int screen = 0;
        static const unsigned int zSound = 0x00B18A5C;
    };

    struct zCSoundSystem {
        static const unsigned int VTBL_SetGlobalReverbPreset = 0x58 / 4;
        static const unsigned int VTBL_LoadSoundFX = 0x04 / 4;
    };

    struct zCParser {
        //static const unsigned int CallFunc = 0x7929F0;
    };

    struct zCMorphMesh {
        static const unsigned int Offset_MorphMesh = 0x38;
        static const unsigned int Offset_TexAniState = 0x40;
        // Shared morph prototype + optional refShape ani. CalcVertPositions zeroes posList, sums the
        // active ani deltas, then adds refShapeAni->vertPosMatrix (or morphRefMeshVertPos) as the base -
        // with no active channels that base IS the rest pose, readable without touching engine state.
        static const unsigned int Offset_MorphProto = 0x34;
        static const unsigned int Offset_RefShapeAni = 0x3C;
        // zCMorphMeshProto members (the per-.MMS shared prototype).
        static const unsigned int Proto_Offset_Name = 0x0C;
        static const unsigned int Proto_Offset_MorphRefMesh = 0x20;
        static const unsigned int Proto_Offset_MorphRefMeshVertPos = 0x24;
        // zCArraySort<zCMorphMeshAni*> - every ani this .MMS can play, written once at load. Same
        // ArraySort_Offset_* layout as the channel array below.
        static const unsigned int Proto_Offset_AniList = 0x28;
        // zCMorphMeshAni members (entries of zCMorphMeshProto::aniList, also shared).
        static const unsigned int Ani_Offset_NumVert = 0x40;
        static const unsigned int Ani_Offset_VertPosMatrix = 0x4C;
        static const unsigned int Ani_Offset_NumFrames = 0x48;
        // zCMorphMeshAni::flags bitfield byte: bit0 discontinuity, bit1 looping, bit2 shape, bit3 refShape.
        static const unsigned int Ani_Offset_Flags = 0x3C;
        static const unsigned int Ani_Mask_Shape = 0x04;
        static const unsigned int Ani_Offset_VertIndexList = 0x44;
        // Active blend channels: zCArraySort<zTMorphAniEntry*>. NOTE the layout is
        // { T* array; int numAlloc; int numInArray; } - the COUNT is the third dword, not the second.
        // zCArrayAdapt reads the second, which is fine for file-loaded arrays (numAlloc == numInArray)
        // but wrong here: this array grows and shrinks as anis start and finish.
        static const unsigned int Offset_AniChannels = 0x6C;
        static const unsigned int ArraySort_Offset_Array = 0x00;
        static const unsigned int ArraySort_Offset_NumInArray = 0x08;
        // zTMorphAniEntry (sizeof 0x2C)
        static const unsigned int Entry_Offset_Ani = 0x00;
        static const unsigned int Entry_Offset_Weight = 0x04;
        static const unsigned int Entry_Offset_ActFrameInt = 0x10;
        static const unsigned int Entry_Offset_NextFrameInt = 0x14;
        static const unsigned int Entry_Offset_Frac = 0x18;
        static const unsigned int AdvanceAnis = 0x00731920;
        static const unsigned int CalcVertexPositions = 0x00731570;
    };

    struct zCModelAni {
        static const unsigned int Offset_NumFrames = 0xD8;
        static const unsigned int Offset_Flags = 0xE0;
        static const unsigned int Mask_FlagIdle = 0x10;
    };

    struct zCMeshSoftSkin {
        //static const unsigned int Offset_NodeIndexList = 0x38C;
        static const unsigned int Offset_VertWeightStream = 0x0FC;
    };

    struct zCModelPrototype {
        // zSTRING modelProtoFileName. Same offset in G1 and G2, classic and addon.
        static const unsigned int Offset_ModelProtoFileName = 0x20;
        static const unsigned int Offset_NodeList = 0x64;
        static const unsigned int Offset_MeshSoftSkinList = 0x64 + 16;
        static const unsigned int LoadModelASC = 0x007298B0;
    };

    struct zCModelMeshLib {
        static const unsigned int Offset_NodeList = 0xB * 4;
        static const unsigned int Offset_MeshSoftSkinList = 0xC * 4;
    };

    struct zCBspLeaf {
        static const unsigned int Size = 0x5C;
    };

    struct zCVobLight {
        static const unsigned int Offset_LightColor = 0x140; // Right before Range
        static const unsigned int Offset_Range = 0x144;
        static const unsigned int Offset_LightInfo = 0x164;
        static const unsigned int Mask_LightEnabled = 0x20;
        static const unsigned int DoAnimation = 0x007932D0;
    };

    struct zFILE {
        static const unsigned int Open = 0x005FDD00;
    };

    struct zCBspNode {
        static const unsigned int RenderIndoor = 0x006BA900;
        static const unsigned int RenderOutdoor = 0x006BACC0;

        //static const unsigned int REPL_RenderIndoorEnd = 0x0052F153;

        //static const unsigned int REPL_RenderOutdoorStart = 0x0052F495;
        //static const unsigned int REPL_RenderOutdoorEnd = 0x0052F69E;
        //static const unsigned int SIZE_RenderOutdoor = 0x211;

    };

    struct zCModelTexAniState {
        static const unsigned int UpdateTexList = 0x00702080;
    };

    struct zCModel {
        static const unsigned int RenderNodeList = 0x00704840;
        static const unsigned int UpdateAttachedVobs = 0x0070BBE0;
        static const unsigned int Offset_HomeVob = 0x60;
        static const unsigned int Offset_ModelProtoList = 0x64;
        static const unsigned int Offset_NodeList = 0x70;
        static const unsigned int Offset_MeshSoftSkinList = 0x7C;
        static const unsigned int Offset_MeshLibList = 0xBC;
        static const unsigned int Offset_AttachedVobList = 0x98;
        static const unsigned int AdvanceAnis = 0x00707D70;
        static const unsigned int SIZE_AdvanceAnis = 0x119E;
        static const unsigned int RPL_AniQuality = 0x0057CCC1;
        static const unsigned int Offset_DrawHandVisualsOnly = 0x174;
        static const unsigned int Offset_ModelFatness = 0x128;
        static const unsigned int Offset_ModelScale = 0x12C;
        static const unsigned int Offset_Flags = 0x1F8;
        static const unsigned int Offset_DistanceModelToCamera = 0x120;
        static const unsigned int Offset_NumActiveAnis = 0x34;
        static const unsigned int GetVisualName = 0x00709240;
        static const unsigned int Offset_AniChannels = 0x38;
    };

    struct zCPathSearch {
        static const unsigned int CorrectPosForNearClip = 0x0;
    };

    struct zCCamera {
        static const unsigned int GetTransform = 0x006D5D90;
        static const unsigned int SetTransform = 0x006D5C30;
        static const unsigned int UpdateViewport = 0x006D6180;
        static const unsigned int Activate = 0x006D5DF0;
        static const unsigned int Offset_NearPlane = 0x900;
        static const unsigned int Offset_FarPlane = 0x8FC;
        static const unsigned int SetFarPlane = 0x006D68F0;
        static const unsigned int BBox3DInFrustum = 0x006D6B00;
        static const unsigned int Var_FreeLook = 0x009A1C0C;
        static const unsigned int SetFOV = 0x006D6050;
        static const unsigned int GetFOV_f2 = 0x006D5FE0;
        static const unsigned int Offset_ConnectedVob = 0x920;
    };

    struct zCProgMeshProto {
        static const unsigned int Offset_PositionList = 0x34;
        static const unsigned int Offset_NormalsList = 0x3C;
        static const unsigned int Offset_Submeshes = 0xA4;
        static const unsigned int Offset_NumSubmeshes = 0xA8;
    };

    struct zCVob {
        static const unsigned int SetCollDetStat = 0x007A7CE0;
        //static const unsigned int SetCollDetDyn = 0x;

        static const unsigned int s_ShowHelperVisuals = 0x00B21214;
        static const unsigned int GetClassHelperVisual = 0x0078C100;

        static const unsigned int Offset_WorldMatrixPtr = 0x3C;
        //static const unsigned int Offset_BoundingBoxWS = 0x40;
        static const unsigned int GetVisual = 0x007A1AE0;
        static const unsigned int SetVisual = 0x0078D660;
        static const unsigned int GetPositionWorld = 0x004E72A0;
        static const unsigned int SetPositionWorld = 0x007A6A00;
        static const unsigned int GetBBoxLocal = 0x007A6080;
        static const unsigned int Offset_HomeWorld = 0x0B8;
        static const unsigned int Offset_GroundPoly = 0x0BC;
        static const unsigned int Offset_Flags = 0x104;
        static const unsigned int MASK_ShowVisual = 0x1;
        static const unsigned int Offset_CameraAlignment = 0x110;
        static const unsigned int SHIFTLR_CameraAlignment = 0x1E;

        static const unsigned int Destructor = 0x00789070;

        static const unsigned int Offset_WorldPosX = 0x48;
        static const unsigned int Offset_WorldPosY = 0x58;
        static const unsigned int Offset_WorldPosZ = 0x68;

        static const unsigned int Offset_SleepingMode = 0x10C;
        static const unsigned int MASK_SkeepingMode = 3;

        static const unsigned int EndMovement = 0x007A8F60;

    };

    struct zCVisual {
        static const unsigned int VTBL_GetFileExtension = 17;
        static const unsigned int Destructor = 0x00791970;
    };



    struct zCDecal {
        static const unsigned int Offset_DecalSettings = 0x34;
        static const unsigned int GetAlphaTestEnabled = 0x006E21E0;
    };

    struct oCSpawnManager {
        static const unsigned int SpawnNpc = 0x005D2410;
    };


    struct zCBspTree {
        static const unsigned int Offset_SectorList = 0x40;
        static const unsigned int Offset_PortalList = 0x4C;
        static const unsigned int AddVob = 0x006BC840;
        static const unsigned int LoadBIN = 0x006C4640;
        static const unsigned int Offset_NumPolys = 0x24;
        static const unsigned int Offset_PolyArray = 0x10;
        static const unsigned int Offset_WorldMesh = 0xC;

        static const unsigned int Offset_RootNode = 0x8;
        static const unsigned int Offset_LeafList = 0x18;
        static const unsigned int Offset_NumLeafes = 0x20;
        static const unsigned int Offset_BspTreeMode = 0x58;

        static const unsigned int Render = 0x006BB880;
        //static const unsigned int SIZE_Render = 0xA48;



        /*static const unsigned int CALL_RenderOutdoor = 0x005307E9;
        static const unsigned int CALL_RenderOutdoor2 = 0x005308C1;
        static const unsigned int CALL_RenderIndoor = 0x0053041C;
        static const unsigned int CALL_RenderIndoor2 = 0x00530432;
        static const unsigned int CALL_RenderIndoor3 = 0x00530490;
        static const unsigned int CALL_RenderIndoor4 = 0x005304A2;
        static const unsigned int CALL_RenderTrivIndoor = 0x005304AB;*/
    };

    /** Layout is identical across G1 1.08k, G1 1.12f and G2 2.6 - plain data, no code addresses. */
    struct zCBspSector {
        static const unsigned int Offset_SectorNodes = 0x14;
        static const unsigned int Offset_SectorIndex = 0x20;
        static const unsigned int Offset_SectorPortals = 0x24;
    };

    struct zCPolygon {
        static const unsigned int Offset_PolyPlane = 0x08;
        static const unsigned int Offset_VerticesArray = 0x00;
        static const unsigned int Offset_FeaturesArray = 0x2C;
        static const unsigned int Offset_NumPolyVertices = 0x30;
        static const unsigned int Offset_PolyFlags = 0x31;
        static const unsigned int Offset_Material = 0x18;
        static const unsigned int Offset_Lightmap = 0x1C;

        // Not determined for Spacer.exe. 0 means unknown.
        static const unsigned int PrepareRendering = 0;
    };

    struct zSTRING {
        static const unsigned int ToChar = 0x08;
        static const unsigned int ConstructorCharPtr = 0x004010C0;
        static const unsigned int DestructorCharPtr = 0x00401160;
    };



    struct zCMaterial {
        static const unsigned int Offset_BspSectorFront = 0x44;
        static const unsigned int Offset_BspSectorBack = 0x48;

        static const unsigned int Offset_Color = 0x38;
        static const unsigned int Offset_Texture = 0x34;
        static const unsigned int Offset_AlphaFunc = 0x74;
        static const unsigned int Offset_MatGroup = 0x40;
        static const unsigned int Offset_TexAniCtrl = 0x4C;

        static const unsigned int InitValues = 0x006EF890;
        static const unsigned int Constructor = 0x006EF430;
        static const unsigned int Destructor = 0x006EF6A0;
        static const unsigned int GetAniTexture = 0x007D4110;

    };

    struct zCTexture {
        static const unsigned int zCTex_D3DInsertTexture = 0x007DE7E0;
        static const unsigned int LoadResourceData = 0x007801D0;
        static const unsigned int GetName = 0x00734DC0;
        static const unsigned int Offset_CacheState = 0x4C;
        static const unsigned int Mask_CacheState = 3;

        static const unsigned int Offset_Flags = 0x88;
        static const unsigned int Mask_FlagHasAlpha = 0x1;
        static const unsigned int Mask_FlagIsAnimated = 0x2;

        static const unsigned int zCResourceTouchTimeStamp = 0x007676C0;
        static const unsigned int zCResourceTouchTimeStampLocal = 0x00767740;

        static const unsigned int Load = 0x0077E390;

        static const unsigned int Offset_Surface = 0xD4;
        static const unsigned int XTEX_BuildSurfaces = 0x007DD960;
        //static const unsigned int Load = 0x005F4360;

        static const unsigned int PrecacheTexAniFrames = 0x0077E350;
    };

    struct zCResourceManager {
        static const unsigned int CacheIn = 0x00767EF0;
        static const unsigned int CacheOut = 0x00768200;
        static const unsigned int PurgeCaches = 0x007678E0;
        static const unsigned int RefreshTexMaxSize = 0x0077FBA0;
        static const unsigned int SetThreadingEnabled = 0x00767AE0;

        // zCResourceManager derives from zCThread (0x18 bytes), classCacheList is the zCArray that
        // follows it: [+0x18] = array, [+0x1C] = numAlloc, [+0x20] = numInArray.
        static const unsigned int Offset_ClassCacheList = 0x18;
        static const unsigned int Offset_ClassCacheCount = 0x20;
        // volatile zBOOL goToSuspend - the flag PurgeCaches uses to park the loader thread
        static const unsigned int Offset_GoToSuspend = 0x60;
        static const unsigned int VTBL_IsThreadRunning = 0x0C;

        // zCResourceManager::zCClassCache
        static const unsigned int SizeOf_ClassCache = 0x1C;
        static const unsigned int Offset_ClassCache_ResClassDef = 0x00;
        static const unsigned int Offset_ClassCache_ResListHead = 0x04;

        static const unsigned int InsertRes = 0;
        static const unsigned int TouchRes = 0;
        static const unsigned int RemoveRes = 0;
    };

    struct zCResource {
        // zCObject base, then nextRes/prevRes/timeStamp, then the zCCriticalSection stateChangeGuard
        // (vtbl + CRITICAL_SECTION = 0x1C bytes), then the bitfield.
        static const unsigned int Offset_RefCtr = 0x04;
        static const unsigned int Offset_NextRes = 0x24;
        static const unsigned int Offset_StateChangeGuard = 0x30;
        // bits 0-1: cacheState (zTResourceCacheState), bit 2: cacheOutLock
        static const unsigned int Offset_Flags = 0x4C;
        // bit 0: managedByResMan
        static const unsigned int Offset_Flags_ManagedByResMan = 0x4E;
    };

    struct oCWorld {
        static const unsigned int EnableVob = 0x005D9920;
        static const unsigned int DisableVob = 0x005D9A40;
        static const unsigned int RemoveFromLists = 0x005D9F70;
    };

    struct zCWorld {
        static const unsigned int Render = 0x007AC5F0;
        static const unsigned int VobAddedToWorld = 0x007AF6C0;
        //static const unsigned int Call_Render_zCBspTreeRender = 0x00621830;
        static const unsigned int Offset_GlobalVobTree = 0x24;
        static const unsigned int LoadWorld = 0x005D9100;
        static const unsigned int VobRemovedFromWorld = 0x007AF800;
        static const unsigned int Offset_SkyControllerOutdoor = 0x0E4;
        static const unsigned int GetActiveSkyController = 0x007AB240;
        static const unsigned int DisposeWorld = 0x007AEC20;
        static const unsigned int DisposeVobs = 0x007AE850;
        static const unsigned int Offset_BspTree = 0x1AC;
    };

    struct zCClassDef {
        static const unsigned int oCNpc = 0x009A7978;
        static const unsigned int oCItem = 0;
        static const unsigned int zCTexture = 0x00B18D18;
        static const unsigned int oCMobInter = 0;
        static const unsigned int oCMOB = 0;
        static const unsigned int zCVobLight = 0;
    };

    struct oCItemContainer {
        static const unsigned int s_Container_Draw = 0;
    };
    
    
    struct zFILE_VDFS
    {
        static const unsigned int StructSize = 0x2a24;

        static const unsigned int Constructor2 = 0;
        static const unsigned int Destructor = 0;
        static const unsigned int Exists = 0;
        static const unsigned int Open = 0;
        static const unsigned int Close = 0;
        static const unsigned int Read = 0;
        static const unsigned int Size = 0;
        static const unsigned int SetPath = 0;
        static const unsigned int zCObjectFactory__CreateZFile = 0;
    };

    struct oCVisualFX
    {
        static const unsigned int Offset_origin = 0x4a8;
        static const unsigned int Offset_orgNode = 0x49c;
        static const unsigned int Offset_emTrjOriginNode_S = 0x17c;
        static const unsigned int Offset_emAdjustShpToOrigin = 0x2d0;
    };
    
    struct zAllocator
    {
        static const unsigned int Malloc = 0;
        static const unsigned int Free = 0;
    };
};
