plasma_library(pfDX11Pipeline
    FOLDER FeatureLib
    SOURCES plDX11Pipeline.cpp plDX11Pipeline.h
)
target_link_libraries(pfDX11Pipeline
    PUBLIC plPipeline
    PRIVATE plAvatar plDrawable plGImage plGLight plSurface d3d11 d3dcompiler
)
