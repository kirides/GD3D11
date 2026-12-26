#pragma once

/** Holds all memorylocations for the selected game */
struct GothicMemoryLocations {
    struct Functions {
        static const unsigned int Alg_Rotation3DNRad = 0x0051CAC0;
        static const int vidGetFPSRate = 0x00502030;
        static const unsigned int HandledWinMain = 0x00506AA0;
    };

    struct GlobalObjects {
        static const unsigned int zCResourceManager = 0x00914898;
        static const unsigned int zCCamera = 0x008B8EE4;
        static const unsigned int oCGame = 0x00920D8C;
        static const unsigned int zCTimer = 0x009150C0;
        static const unsigned int DInput7DeviceMouse = 0x008B2E20;
        static const unsigned int DInput7DeviceKeyboard = 0x008B2E14;
        static const unsigned int zCInput = 0x008B2798;
        static const unsigned int s_globFreePart = 0x008BA1F8;
        static const unsigned int zCOption = 0x008AE3AC;
        static const unsigned int zRenderer = 0x0090BD90;
        static const unsigned int screen = 0;
        static const unsigned int sysEvents = 0x00509530;
    };

    struct zCPolyStrip {
        static const unsigned int Offset_Material = 0x34;

        static const unsigned int SetVisibleSegments = 0x005B82A0;
        static const unsigned int AlignToCamera = 0x005B8EC0;
        static const unsigned int Render = 0x005B8360;

        static const unsigned int RenderDrawPolyReturn = 0x005B8850;
    };

    struct zCFlash {
        static const unsigned int Destructor = 0x004D09B0;
        static const unsigned int SetVisualUsedBy = 0x004D0CA0;
        static const unsigned int Update = 0x004D1CC0;

        static const unsigned int Offset_LifeTime = 0x34;
        static const unsigned int Offset_StartPosX = 0x50;
        static const unsigned int Offset_StartPosY = 0x54;
        static const unsigned int Offset_StartPosZ = 0x58;
        static const unsigned int Offset_EndPosX = 0x5C;
        static const unsigned int Offset_EndPosY = 0x60;
        static const unsigned int Offset_EndPosZ = 0x64;
        static const unsigned int Offset_BoltB = 0x4C;
        static const unsigned int Offset_BoltA = 0x48;
        static const unsigned int Offset_ChildrenTable = 0xA8;
        static const unsigned int Offset_ChildrenSize = 0xB0;
    };

    struct zCQuadMark {
        static const unsigned int Constructor = 0x005C8490;
        static const unsigned int Destructor = 0x005C86E0;
        static const unsigned int CreateQuadMark = 0x005C9DB0;
        static const unsigned int ProcessAniTracker = 0x005CA410;
        static const unsigned int Offset_QuadMesh = 0x34;
        static const unsigned int Offset_Material = 0x3C;
        static const unsigned int Offset_ConnectedVob = 0x38;
        static const unsigned int Offset_DontRepositionConnectedVob = 0x48;
        static const unsigned int Offset_AlphaFadeSpeed = 0x44;
        static const unsigned int Offset_AniTrackerNum = 0x54;   // quadMarkAniTracker (zCArray at 0x4C).NumInArray
    };

    struct zCRndD3D {
        static const unsigned int VidSetScreenMode = 0x0075C500;
        static const unsigned int DrawLineZ = 0x00752C90;
        static const unsigned int DrawLine = 0x00752A70;
        static const unsigned int DrawPoly = 0x00750960;
        static const unsigned int DrawPolySimple = 0x007501C0;
        static const unsigned int CacheInSurface = 0x007565D0;
        static const unsigned int CacheOutSurface = 0x00756A60;
        static const unsigned int XD3D_SetRenderState = 0x007546B0;
        static const unsigned int XD3D_SetTexture = 0x00754240;

        static const unsigned int RenderScreenFade = 0x0054E810;
        static const unsigned int RenderCinemaScope = 0x0054E8E0;

        static const unsigned int Offset_RenderState = 0x34;
        static const unsigned int Offset_BoundTexture = 0x80E38;
        // xd3d_actStatus and the fields DrawPolySimple reads from it
        static const unsigned int Offset_ActStatus = 0x434;
        static const unsigned int ActStatus_Offset_Filter = 0x10;
        static const unsigned int ActStatus_Offset_AlphaFunc = 0x2C;
        static const unsigned int ActStatus_Offset_AlphaSource = 0x30;
        static const unsigned int ActStatus_Offset_AlphaFactor = 0x34;
        static const unsigned int Offset_Width = 0x984;
        static const unsigned int Offset_Height = 0x988;

        static const unsigned int SetFog_Offset = 0x28;
        static const unsigned int GetFog_Offset = 0x2C;
        static const unsigned int SetBilerpFilterEnabled_Offset = 0x50;
        static const unsigned int GetBilerpFilterEnabled_Offset = 0x54;
        static const unsigned int GetZBufferWriteEnabled_Offset = 0x68;
        static const unsigned int SetZBufferWriteEnabled_Offset = 0x6C;
        static const unsigned int GetZBufferCompare_Offset = 0x70;
        static const unsigned int SetZBufferCompare_Offset = 0x74;
        static const unsigned int SetAlphaBlendFunc_Offset = 0x88;
        static const unsigned int GetAlphaBlendFunc_Offset = 0x8C;
        static const unsigned int Vid_Blit_Offset = 0xD8;
        static const unsigned int SetViewport_Offset = 0x134;
        static const unsigned int SetTextureStageState_Offset = 0x148;

        static const unsigned int DDRAW7 = 0x00971FAC;
        static const unsigned int D3DDevice7 = 0x00971FB4;
    };

    struct zCOption {
        static const unsigned int GetDirectory = 0x00467400;
        static const unsigned int ReadInt = 0x004645B0;
        static const unsigned int ReadBool = 0x00464330;
        static const unsigned int ReadDWORD = 0x004646C0;
        static const unsigned int ReadReal = 0;
        static const unsigned int WriteString = 0x00463FB0;
        static const unsigned int Offset_CommandLine = 0x284;
    };

    struct zFILE {
        static const unsigned int Open = 0x00444850;
    };

    struct zCMesh {
        static const unsigned int Offset_Polygons = 0x44;
        static const unsigned int Offset_NumPolygons = 0x34;
    };

    struct zCMeshSoftSkin {
        static const unsigned int Offset_VertWeightStream = 0x0F8;
    };

    struct zCSkyController_Outdoor {
        static const unsigned int OBJ_ActivezCSkyController = 0x00914A80;

        // Stock zCSkyControler_Outdoor::RenderSkyPre. Never called - only compared against the live
        // controller's vtable slot to detect a derived controller. See HasDerivedRenderSkyPre().
        static const unsigned int RenderSkyPre = 0x005DE790;

        // Same MEMBER layout as 1.08k (only code addresses moved between the two G1 builds — note this header
        // shares its Offset_MasterTime/Offset_FarZ/Offset_OutdoorRainFXWeight values with it verbatim), so the
        // planet/fog-scale offsets verified against ZenGin/Gothic_I_Classic/API/zSky.h apply here too.
        static const unsigned int Offset_Planets = 0x5DC;
        static const unsigned int Offset_ResultFogScale = 0x560;
        static const unsigned int Offset_MasterTime = 0x6C;
        // float dayCounter (zCSkyControler_Outdoor::dayCounter), 0 = unknown offset
        static const unsigned int Offset_DayCounter = 0;
        static const unsigned int Offset_LastMasterTime = 0x70;
        static const unsigned int Offset_MasterState = 0x74;
        static const unsigned int Offset_SkyLayerState = 0;

        static const unsigned int Offset_InitDone = 0x68;
        static const unsigned int Init = 0x005DA640;
        static const unsigned int Interpolate = 0; // not determined for 1.12f

		static const unsigned int Offset_FarZ = 0x56C;
        static const unsigned int Offset_Color = 0x580;

        static const unsigned int SetCameraLocationHint = 0x005DA380;

        static const unsigned int LOC_SunVisibleStart = 0x5DEC69;
        static const unsigned int LOC_SunVisibleEnd = 0x5DEC75;

        static const unsigned int LOC_ProcessRainFXNOPStart = 0x005DEE97;
        static const unsigned int LOC_ProcessRainFXNOPEnd = 0x005DEF96;

        static const unsigned int ProcessRainFX = 0x005DECA0;
        static const unsigned int Offset_OutdoorRainFXWeight = 0x66C;
        static const unsigned int Offset_TimeStartRain = 0x678;
        static const unsigned int Offset_TimeStopRain = 0x67C;
    };

    struct zCSkyController {
        static const unsigned int VTBL_RenderSkyPre = 20;
        static const unsigned int VTBL_RenderSkyPost = 21;
        static const unsigned int static_skyEffectsEnabled = 0x887EDC; // int*
        static const unsigned int ClearBackground = 0;
        static const unsigned int ADDR_HintLightning = 0; // G1's zCRenderManager has no hintLightning
        // zCSkyControler_Mid, the shared base of the indoor and outdoor controller
        static const unsigned int GetUnderwaterFX = 0x5D8600;
    };

    struct zCParticleEmitter {
        static const unsigned int Offset_VisIsQuadPoly = 0x190;
        static const unsigned int Offset_VisTexture = 0x2DC;
        static const unsigned int Offset_VisAlignment = 0x2E4;
        static const unsigned int Offset_VisAlphaBlendFunc = 0x308;
        static const unsigned int Offset_VisTexAniIsLooping = 0x198;

        static const unsigned int Offset_VisShpRender = 0xBC;
        static const unsigned int Offset_VisShpType = 0x258;
        static const unsigned int Offset_VisShpMesh = 0x26C;
    };

    struct zCStaticPfxList {
        static const unsigned int TouchPFX = 0x005A8B30;
    };

    struct zERROR {
        // Start/End for problematic SendMessage-Broadcast which causes the game to conflict with other applications
        //static const unsigned int BroadcastStart = 0x0044CB2D;
        //static const unsigned int BroadcastEnd = 0x0044CB3C;
    };

    struct zCPathSearch {
        static const unsigned int CorrectPosForNearClip = 0x0;
    };

    struct zCCamera {
        static const unsigned int GetTransform = 0x0054D440;
        static const unsigned int SetTransform = 0x0054D2E0;
        static const unsigned int UpdateViewport = 0x0054D830;
        static const unsigned int Activate = 0x0054D4A0;
        static const unsigned int SetFarPlane = 0x0054DD00;
        static const unsigned int BBox3DInFrustum = 0x0054DEA0;
        static const unsigned int SetFOV = 0x0054D700;
        static const unsigned int GetFOV_f2 = 0x0054D690;

        static const unsigned int Offset_FarPlane = 0x8E0;
        static const unsigned int Offset_NearPlane = 0x8E4;
        static const unsigned int Offset_ScreenFadeEnabled = 0x8C0;
        static const unsigned int Offset_ScreenFadeColor = 0x8C4;
        static const unsigned int Offset_CinemaScopeEnabled = 0x8C8;
        static const unsigned int Offset_CinemaScopeColor = 0x8CC;
        static const unsigned int Offset_PolyMaterial = 0x8BC;
        static const unsigned int Offset_ConnectedVob = 0x904;
    };

    struct zCVob {
        static const unsigned int Offset_WorldMatrixPtr = 0x3C;
        static const unsigned int GetVisual = 0x0060A0A0;
        static const unsigned int SetVisual = 0x005F63E0;
        static const unsigned int GetPositionWorld = 0x0060EB60;
        static const unsigned int Offset_GroundPoly = 0x0AC;
        static const unsigned int DoFrameActivity = 0x005F6BE0;
        static const unsigned int GetBBoxLocal = 0x0060E470;
        static const unsigned int Offset_HomeWorld = 0x0A8;
        static const unsigned int Offset_Type = 0x0A0;

        static const unsigned int Offset_Flags = 0xE4;
        static const unsigned int Offset_VobTree = 0x24;
        static const unsigned int Offset_VobAlpha = 0xBC;
        static const unsigned int MASK_ShowVisual = 0x1;
        static const unsigned int MASK_VisualAlpha = 0x4;
        static const unsigned int MASK_DynColl = 0x80; // (1 << 7) collDetectionDynamic CHECK_DX11_NEW not sure
        static const unsigned int Offset_CameraAlignment = 0xF0;
        static const unsigned int SHIFTLR_CameraAlignment = 0x1E;

        static const unsigned int Destructor = 0x005F2490;

        static const unsigned int Offset_WorldPosX = 0x48;
        static const unsigned int Offset_WorldPosY = 0x58;
        static const unsigned int Offset_WorldPosZ = 0x68;

        static const unsigned int Offset_WorldBBOX = 0x7C;
        static const unsigned int Offset_SleepingMode = 0xEC;
        static const unsigned int MASK_SkeepingMode = 3;

        static const unsigned int EndMovement = 0x00611840;
        static const unsigned int SetSleeping = 0x005F68A0;
    };

    struct zCInput {
        static const unsigned int GetDeviceEnabled = 0x004D8720;
        static const unsigned int SetDeviceEnabled = 0x004D86E0;
        static const unsigned int ClearKeyBuffer = 0x004D8AF0;

        static const unsigned int GetKey_Offset = 0x2C;
        static const unsigned int ProcessInputEvents_Offset = 0x70;
    };

    struct zCInput_Win32 {
        static const unsigned int GetKey = 0;
        static const unsigned int ProcessInputEvents = 0;
    };

    struct zCVisual {
        static const unsigned int VTBL_GetFileExtension = 17;
        static const unsigned int Destructor = 0x005F9870;
    };

    struct zCBspTree {
        static const unsigned int Offset_SectorList = 0x40;
        static const unsigned int Offset_PortalList = 0x4C;
        static const unsigned int AddVob = 0x005344B0;
        static const unsigned int LoadBIN = 0x0053B550;
        static const unsigned int Offset_NumPolys = 0x24;
        static const unsigned int Offset_PolyArray = 0x10;
        static const unsigned int Offset_RootNode = 0x8;
        static const unsigned int Offset_WorldMesh = 0xC;
        static const unsigned int Offset_LeafList = 0x18;
        static const unsigned int Offset_NumLeafes = 0x20;
        static const unsigned int Offset_ArrPolygon = 0x4C;
        static const unsigned int Offset_BspTreeMode = 0x58;
        static const unsigned int Render = 0x005335A0;
    };

    /** Layout is identical across G1 1.08k, G1 1.12f and G2 2.6 - plain data, no code addresses. */
    struct zCBspSector {
        static const unsigned int Offset_SectorNodes = 0x14;
        static const unsigned int Offset_SectorIndex = 0x20;
        static const unsigned int Offset_SectorPortals = 0x24;
    };

    struct zCBspBase {
        static const unsigned int CollectPolysInBBox3D = 0x00535F20;
        static const unsigned int CheckRayAgainstPolys = 0x00534F30;
        static const unsigned int CheckRayAgainstPolysCache = 0x00535270;
        static const unsigned int CheckRayAgainstPolysNearestHit = 0x00535090;

    };

    struct zCCollObjectCharacter {
        static const unsigned int FindFloorWaterCeiling = 0x00553F10;   // __fastcall( zVEC3 const&, zTSpatialState& )
    };

    struct zCPolygon {
        static const unsigned int Offset_PolyPlane = 0x08;
        static const unsigned int Offset_VerticesArray = 0x00;
        static const unsigned int Offset_FeaturesArray = 0x2C;
        static const unsigned int Offset_NumPolyVertices = 0x30;
        static const unsigned int Offset_PolyFlags = 0x31;
        static const unsigned int Offset_Material = 0x18;
        static const unsigned int Offset_Lightmap = 0x1C;

        static const unsigned int GetLightStatAtPos = 0x005B3950;
        static const unsigned int AllocVerts = 0x005B59A0;
        static const unsigned int CalcNormal = 0x005B24D0;
        static const unsigned int PrepareRendering = 0x005B2060;

        static const unsigned int Constructor = 0x005B19F0;
        static const unsigned int Destructor = 0x005B1A20;

        static const unsigned int Size = 0x38;
    };

    struct zCThread {
        static const unsigned int SuspendThread = 0x005ECF70;
        static const unsigned int Offset_SuspendCount = 0x0C;
    };

    struct zCBspLeaf {
        static const unsigned int Size = 0x5C;
    };

    struct zSTRING {
        static const unsigned int ToChar = 0x08;
        static const unsigned int ConstructorEmptyPtr = 0x00402F90;
        static const unsigned int ConstructorCharPtr = 0x004010C0;
        static const unsigned int DestructorCharPtr = 0x00401160;
        static const unsigned int OperatorAssignCharPtr = 0x004D5310;
        static const unsigned int OperatorAssignString = 0x005988F0;
    };

    struct zCModelPrototype {
        // zSTRING modelProtoFileName. Same offset in G1 and G2, classic and addon.
        static const unsigned int Offset_ModelProtoFileName = 0x20;
        static const unsigned int Offset_NodeList = 0x74;
    };

    struct zCModelTexAniState {
        static const unsigned int UpdateTexList = 0x005759B0;
    };

    struct zCMaterial {
        static const unsigned int Offset_BspSectorFront = 0x44;
        static const unsigned int Offset_BspSectorBack = 0x48;
        static const unsigned int Offset_Color = 0x38;
        static const unsigned int Offset_Texture = 0x34;
        static const unsigned int Offset_AlphaFunc = 0x70;
        static const unsigned int Offset_MatGroup = 0x40;
        static const unsigned int Offset_TexAniCtrl = 0x4C;

        static const unsigned int Offset_Flags = 0x6C;
        static const unsigned int Offset_TexAniMapDelta = 0x7C;
        static const unsigned int Mask_FlagTexAniMap = 0x4;

        static const unsigned int InitValues = 0x00565790;
        static const unsigned int Constructor = 0x00565370;
        static const unsigned int Destructor = 0x005655E0;
        static const unsigned int GetAniTexture = 0x00751320;
        static const unsigned int AdvanceAni = 0x00566ED0;

    };

    struct zCObject {
        static const unsigned int GetObjectName = 0x005A54F0;
    };

    struct zCTexture {
        static const unsigned int zCTex_D3DInsertTexture = 0x00759E90;
        static const unsigned int LoadResourceData = 0x005E9020;
        static const unsigned int Load = 0x005E73B0;   // static __cdecl zCTexture::Load( zSTRING&, int ), multi-channel
        static const unsigned int Offset_CacheState = 0x4C;
        static const unsigned int Offset_NextFrame = 0x58;
        static const unsigned int Offset_ActAniFrame = 0x70;
        static const unsigned int Offset_AniFrames = 0x7C;
        static const unsigned int Mask_CacheState = 3;

        static const unsigned int Offset_Flags = 0x88;
        static const unsigned int Mask_FlagHasAlpha = 0x1;
        static const unsigned int Mask_FlagIsAnimated = 0x2;

        static const unsigned int zCResourceTouchTimeStamp = 0x005D2C40;
        static const unsigned int zCResourceTouchTimeStampLocal = 0x005D2CD0;

        static const unsigned int Offset_Surface = 0xD4;

        static const unsigned int PrecacheTexAniFrames = 0x005E7370;
    };

    struct zCBinkPlayer {
        static const unsigned int PlayInit = 0x00471740;
        static const unsigned int PlayDeinit = 0x00471790;
        static const unsigned int OpenVideo = 0x00471350;
        static const unsigned int CloseVideo = 0x00471510;
        static const unsigned int Offset_IsLooping = 0x18;
        static const unsigned int Offset_IsPaused = 0x1C;
        static const unsigned int Offset_IsPlaying = 0x20;
        static const unsigned int Offset_SoundOn = 0x24;
        static const unsigned int Offset_VideoHandle = 0x30;
        static const unsigned int Offset_DisallowInputHandling = 0x84;

        static const unsigned int Stop_Offset = 0x20;

        static const unsigned int PlayHandleEvents_Base = 0x00441AB0;
        static const unsigned int PlayHandleEvents_Func = 0x00424960;
        static const unsigned int PlayHandleEvents_Vtable = 0x00813FD8;
        static const unsigned int SetSoundVolume_Func = 0x00441D30;
        static const unsigned int SetSoundVolume_Vtable = 0x00813FCC;
        static const unsigned int ToggleSound_Func = 0x00441CE0;
        static const unsigned int ToggleSound_Vtable = 0x00813FC8;
        static const unsigned int Pause_Func = 0x00441A70;
        static const unsigned int Pause_Vtable = 0x00813FB8;
        static const unsigned int Unpause_Func = 0x00441A90;
        static const unsigned int Unpause_Vtable = 0x00813FBC;
        static const unsigned int IsPlaying_Func = 0x00441AC0;
        static const unsigned int IsPlaying_Vtable = 0x00813FC4;
        static const unsigned int PlayGotoNextFrame_Func = 0x00441860;
        static const unsigned int PlayGotoNextFrame_Vtable = 0x00813FD0;
        static const unsigned int PlayWaitNextFrame_Func = 0x00441870;
        static const unsigned int PlayWaitNextFrame_Vtable = 0x00813FD4;
        static const unsigned int PlayFrame_Func = 0x004418B0;
        static const unsigned int PlayFrame_Vtable = 0x0081449C;
        static const unsigned int PlayInit_Func = 0x00440390;
        static const unsigned int PlayInit_Vtable = 0x00814498;
        static const unsigned int PlayDeinit_Func = 0x00440FB0;
        static const unsigned int PlayDeinit_Vtable = 0x008144A0;
        static const unsigned int OpenVideo_Func = 0x0043F3D0;
        static const unsigned int OpenVideo_Vtable = 0x00814490;
        static const unsigned int CloseVideo_Func = 0x004400B0;
        static const unsigned int CloseVideo_Vtable = 0x00813FA8;
    };

    struct oCSpawnManager {
        static const unsigned int SpawnNpc = 0x00707230;
        static const unsigned int CheckInsertNpc = 0x00706880;
        static const unsigned int CheckRemoveNpc = 0x007075C0;
    };

    struct zCDecal {
        static const unsigned int Offset_DecalSettings = 0x34;
    };

    struct zCResourceManager {
        static const unsigned int CacheIn = 0x005D3450;
        static const unsigned int PurgeCaches = 0x005D2E70;
        static const unsigned int RefreshTexMaxSize = 0x005E89A0;
        static const unsigned int SetThreadingEnabled = 0x005D3000;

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

    struct zCMenu {
        static const unsigned int GetActive = 0; // not located in this binary
        static const unsigned int Offset_Name = 0xC28; // zSTRING
    };

    struct CGameManager {
        static const unsigned int Done = 0x0; // not located in this binary yet
        static const unsigned int IntroduceChapter = 0x0;
        static const unsigned int ChapterPending = 0x0;
        static const unsigned int RunLoopSysEventCallSite = 0x0;
        static const unsigned int ApplySettingsTexMaxSizeCheck = 0x0;
        static const unsigned int ApplySettingsTexMaxSizeSkip = 0x0;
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

    struct zCProgMeshProto {
        static const unsigned int Offset_PositionList = 0x34;
        static const unsigned int Offset_NormalsList = 0x3C;
        static const unsigned int Offset_Submeshes = 0xA4;
        static const unsigned int Offset_NumSubmeshes = 0xA8;
    };

    struct zCWorld {
        static const unsigned int Render = 0x00614D70;
        static const unsigned int Destructor = 0x006137E0;
        static const unsigned int LoadWorld = 0x00619EC0;
        static const unsigned int VobRemovedFromWorld = 0x006174A0;
        static const unsigned int VobAddedToWorld = 0x00617340;
        static const unsigned int Offset_GlobalVobTree = 0x24;
        static const unsigned int Call_Render_zCBspTreeRender = 0x00614E45;
        static const unsigned int Offset_SkyControllerOutdoor = 0x0D0;
        static const unsigned int DisposeVobs = 0x00616570;
        static const unsigned int Offset_BspTree = 0x198;
        static const unsigned int RemoveVob = 0x00617690;
    };

    struct oCWorld {
        static const unsigned int EnableVob = 0x0070EC50;
        static const unsigned int DisableVob = 0x0070ED90;
        static const unsigned int RemoveFromLists = 0x0070F2B0;
        static const unsigned int RemoveVob = 0x0070E9D0;
    };

    struct zCBspNode {
        /*static const unsigned int RenderIndoor = 0x0052A3E0;
        static const unsigned int RenderOutdoor = 0x0052A7B0;
        static const unsigned int REPL_RenderIndoorEnd = 0x0052A47D;

        static const unsigned int REPL_RenderOutdoorStart = 0x0052A7B0;
        static const unsigned int REPL_RenderOutdoorEnd = 0x0052A9BA;
        static const unsigned int SIZE_RenderOutdoor = 0x252;*/

    };

    struct oCNPC {
        static const unsigned int ResetPos = 0x0078EA60;
        static const unsigned int Enable = 0x006D4820;
        static const unsigned int Disable = 0x006D4510;
        static const unsigned int InitModel = 0x006C69B0;
        static const unsigned int IsAPlayer = 0x006D0D70;
        static const unsigned int GetName = 0x006BD8F0;
        static const unsigned int HasFlag = 0x006BEB10;
        static const unsigned int GetInvSlot_zString = 0;
    };

    struct oCGame {
        static const unsigned int EnterWorld = 0x00665950;
        static const unsigned int TestKeys = 0x0068C290;
        static const unsigned int Var_Player = 0x00923134;
        static const unsigned int Offset_GameView = 0x30;
        static const unsigned int Offset_SingleStep = 0x118;
    };

    struct zCViewDraw {
        static const unsigned int GetScreen = 0x00795F10;
        static const unsigned int SetVirtualSize = 0x00797840;
    };

    struct zCView {
        static const unsigned int SetMode = 0x0073C950;
        static const unsigned int Vid_SetMode = 0x005CB910;
        static const unsigned int REPL_SetMode_ModechangeStart = 0x0073C979;
        static const unsigned int REPL_SetMode_ModechangeEnd = 0x0073C988;
        static const unsigned int PrintTimed = 0x007385A0;

        static const unsigned int PrintChars = 0x0073A580;
        static const unsigned int CreateText = 0x0073AD20;
    };

    struct zCVobLight {
        static const unsigned int Offset_LightColor = 0x120;
        static const unsigned int Offset_Range = 0x124;
        static const unsigned int Offset_LightInfo = 0x144;
        static const unsigned int Mask_LightEnabled = 0x20;
        static const unsigned int Offset_IsStatic = 0x164;
        static const unsigned int DoAnimation = 0x005FB340;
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
        // G1 lacks G2's zCMorphMesh::m_bUsesAlphaTesting at 0x68, so the array sits 4 bytes earlier here.
        static const unsigned int Offset_AniChannels = 0x68;
        static const unsigned int ArraySort_Offset_Array = 0x00;
        static const unsigned int ArraySort_Offset_NumInArray = 0x08;
        // zTMorphAniEntry (sizeof 0x2C)
        static const unsigned int Entry_Offset_Ani = 0x00;
        static const unsigned int Entry_Offset_Weight = 0x04;
        static const unsigned int Entry_Offset_ActFrameInt = 0x10;
        static const unsigned int Entry_Offset_NextFrameInt = 0x14;
        static const unsigned int Entry_Offset_Frac = 0x18;
        static const unsigned int AdvanceAnis = 0x005A1E90;
        static const unsigned int CalcVertexPositions = 0x005A19E0;

    };

    struct zCParticleFX {
        static const unsigned int Offset_FirstParticle = 0x34;
        static const unsigned int Offset_TimeScale = 0x8C;
        static const unsigned int Offset_LocalFrameTimeF = 0x90;
        static const unsigned int Offset_PrivateTotalTime = 0x84;
        static const unsigned int Offset_LastTimeRendered = 0x88;
        static const unsigned int Offset_Emitters = 0x54;
        static const unsigned int Offset_ConnectedVob = 0x70;

        static const unsigned int OBJ_s_pfxList = 0x008BA1E0;
        static const unsigned int OBJ_s_partMeshQuad = 0x008BA200;
        static const unsigned int CheckDependentEmitter = 0x005ACC20;
        static const unsigned int UpdateParticle = 0x005AABF0;

        static const unsigned int CreateParticlesUpdateDependencies = 0x005AA930;
        static const unsigned int SetVisualUsedBy = 0x005A9390;
        static const unsigned int Destructor = 0x005A88D0;
        static const unsigned int UpdateParticleFX = 0x005AA850;
        static const unsigned int GetVisualDied = 0x005A8880;
    };

    struct zCModel {
        static const unsigned int RenderNodeList = 0x00577E70;
        static const unsigned int UpdateAttachedVobs = 0x0057F330;
        static const unsigned int SearchNode = 0x0057C810;
        static const unsigned int Offset_HomeVob = 0x54;
        static const unsigned int Offset_ModelProtoList = 0x58;
        static const unsigned int Offset_NodeList = 0x64;
        static const unsigned int Offset_MeshSoftSkinList = 0x70;
        static const unsigned int Offset_MeshLibList = 0xB0;
        static const unsigned int Offset_AttachedVobList = 0x8C;
        static const unsigned int Offset_Flags = 0x1CC;
        static const unsigned int Offset_ModelFatness = 0x118;
        static const unsigned int Offset_ModelScale = 0x11C;
        static const unsigned int Offset_DistanceModelToCamera = 0x114;
        static const unsigned int Offset_NumActiveAnis = 0x34;
        static const unsigned int GetVisualName = 0x0057C770;
    };

    struct zCClassDef {
        static const unsigned int oCNpc = 0x00922830;
        static const unsigned int oCItem = 0;
        static const unsigned int zCTexture = 0x00914FE0;
        static const unsigned int oCVisualFX = 0x008AF438;
        static const unsigned int oCMobInter = 0;
        static const unsigned int oCMOB = 0;
        static const unsigned int zCVobLight = 0;
    };

    struct oCInformationManager
    {
        static const unsigned int GetInformationManager = 0x00768F70;
        static const unsigned int IsDoneOffset = 0x2C;
    };

    struct oCItemContainer {
        static const unsigned int s_Container_Draw = 0;
    };

    class VobTypes // vftables
    {
    public:
        static const unsigned int
            Npc = 0x820EF4,
            Mob = 0x820CB0,
            Item = 0x82001C,
            Mover = 0x81EF04,
            MobFire = 0x820984,
            VobLight = 0x81E4CC;
    protected:
        VobTypes() {}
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
        static const unsigned int Offset_origin = 0x458;
        static const unsigned int Offset_orgNode = 0x44c;
        static const unsigned int Offset_emTrjOriginNode_S = 0x15c;
        static const unsigned int Offset_emAdjustShpToOrigin = 0x29c;
    };
    
    struct zAllocator
    {
        static const unsigned int Malloc = 0;
        static const unsigned int Free = 0;
    };
};
