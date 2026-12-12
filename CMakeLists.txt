cmake_minimum_required(VERSION 3.23)

project(papas)

add_executable(papas)

target_sources(papas
    PRIVATE
        papas.cpp
)

target_compile_features(papas PRIVATE cxx_std_20)
