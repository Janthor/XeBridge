#ifndef OVERRIDE_xessGetVersion
API int xessGetVersion(void* a0) { return (int)call(ID_xessGetVersion, (uint64_t)a0, 0, 0, 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessGetIntelXeFXVersion
API int xessGetIntelXeFXVersion(void* a0, void* a1) { return (int)call(ID_xessGetIntelXeFXVersion, (uint64_t)a0, (uint64_t)a1, 0, 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessGetProperties
API int xessGetProperties(void* a0, void* a1, void* a2) { return (int)call(ID_xessGetProperties, (uint64_t)a0, (uint64_t)a1, (uint64_t)a2, 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessGetInputResolution
API int xessGetInputResolution(void* a0, void* a1, void* a2, void* a3) { return (int)call(ID_xessGetInputResolution, (uint64_t)a0, (uint64_t)a1, (uint64_t)a2, (uint64_t)a3, 0, 0); }
#endif
#ifndef OVERRIDE_xessGetOptimalInputResolution
API int xessGetOptimalInputResolution(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5) { return (int)call(ID_xessGetOptimalInputResolution, (uint64_t)a0, (uint64_t)a1, (uint64_t)a2, (uint64_t)a3, (uint64_t)a4, (uint64_t)a5); }
#endif
#ifndef OVERRIDE_xessGetJitterScale
API int xessGetJitterScale(void* a0, void* a1, void* a2) { return (int)call(ID_xessGetJitterScale, (uint64_t)a0, (uint64_t)a1, (uint64_t)a2, 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessGetVelocityScale
API int xessGetVelocityScale(void* a0, void* a1, void* a2) { return (int)call(ID_xessGetVelocityScale, (uint64_t)a0, (uint64_t)a1, (uint64_t)a2, 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessDestroyContext
API int xessDestroyContext(void* a0) { return (int)call(ID_xessDestroyContext, (uint64_t)a0, 0, 0, 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessSetJitterScale
API int xessSetJitterScale(void* a0, float a1, float a2) { return (int)call(ID_xessSetJitterScale, (uint64_t)a0, F(a1), F(a2), 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessSetVelocityScale
API int xessSetVelocityScale(void* a0, float a1, float a2) { return (int)call(ID_xessSetVelocityScale, (uint64_t)a0, F(a1), F(a2), 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessSetExposureMultiplier
API int xessSetExposureMultiplier(void* a0, float a1) { return (int)call(ID_xessSetExposureMultiplier, (uint64_t)a0, F(a1), 0, 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessGetExposureMultiplier
API int xessGetExposureMultiplier(void* a0, void* a1) { return (int)call(ID_xessGetExposureMultiplier, (uint64_t)a0, (uint64_t)a1, 0, 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessSetMaxResponsiveMaskValue
API int xessSetMaxResponsiveMaskValue(void* a0, float a1) { return (int)call(ID_xessSetMaxResponsiveMaskValue, (uint64_t)a0, F(a1), 0, 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessGetMaxResponsiveMaskValue
API int xessGetMaxResponsiveMaskValue(void* a0, void* a1) { return (int)call(ID_xessGetMaxResponsiveMaskValue, (uint64_t)a0, (uint64_t)a1, 0, 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessIsOptimalDriver
API int xessIsOptimalDriver(void* a0) { return (int)call(ID_xessIsOptimalDriver, (uint64_t)a0, 0, 0, 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessForceLegacyScaleFactors
API int xessForceLegacyScaleFactors(void* a0, bool a1) { return (int)call(ID_xessForceLegacyScaleFactors, (uint64_t)a0, (uint64_t)a1, 0, 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessGetPipelineBuildStatus
API int xessGetPipelineBuildStatus(void* a0) { return (int)call(ID_xessGetPipelineBuildStatus, (uint64_t)a0, 0, 0, 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessVKGetRequiredInstanceExtensions
API int xessVKGetRequiredInstanceExtensions(void* a0, void* a1, void* a2) { return (int)call(ID_xessVKGetRequiredInstanceExtensions, (uint64_t)a0, (uint64_t)a1, (uint64_t)a2, 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessVKGetRequiredDeviceExtensions
API int xessVKGetRequiredDeviceExtensions(void* a0, void* a1, void* a2, void* a3) { return (int)call(ID_xessVKGetRequiredDeviceExtensions, (uint64_t)a0, (uint64_t)a1, (uint64_t)a2, (uint64_t)a3, 0, 0); }
#endif
#ifndef OVERRIDE_xessVKGetRequiredDeviceFeatures
API int xessVKGetRequiredDeviceFeatures(void* a0, void* a1, void* a2) { return (int)call(ID_xessVKGetRequiredDeviceFeatures, (uint64_t)a0, (uint64_t)a1, (uint64_t)a2, 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessVKCreateContext
API int xessVKCreateContext(void* a0, void* a1, void* a2, void* a3) { return (int)call(ID_xessVKCreateContext, (uint64_t)a0, (uint64_t)a1, (uint64_t)a2, (uint64_t)a3, 0, 0); }
#endif
#ifndef OVERRIDE_xessVKBuildPipelines
API int xessVKBuildPipelines(void* a0, void* a1, bool a2, void* a3) { return (int)call(ID_xessVKBuildPipelines, (uint64_t)a0, (uint64_t)a1, (uint64_t)a2, (uint64_t)a3, 0, 0); }
#endif
#ifndef OVERRIDE_xessVKInit
API int xessVKInit(void* a0, void* a1) { return (int)call(ID_xessVKInit, (uint64_t)a0, (uint64_t)a1, 0, 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessVKGetInitParams
API int xessVKGetInitParams(void* a0, void* a1) { return (int)call(ID_xessVKGetInitParams, (uint64_t)a0, (uint64_t)a1, 0, 0, 0, 0); }
#endif
#ifndef OVERRIDE_xessVKExecute
API int xessVKExecute(void* a0, void* a1, void* a2) { return (int)call(ID_xessVKExecute, (uint64_t)a0, (uint64_t)a1, (uint64_t)a2, 0, 0, 0); }
#endif
