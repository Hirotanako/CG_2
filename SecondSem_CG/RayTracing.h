#pragma once
#include <vector>
#include <algorithm>
#include <d3d12.h>
#include <wrl/client.h>
#include <utility>
#include "ObjLoader.h"
#include <DirectXMath.h>

using Microsoft::WRL::ComPtr;

void ThrowIfFailed(HRESULT hr);

class RayTracing{
public:
	static bool CanSupportTechnology(ID3D12Device5* device, ID3D12GraphicsCommandList4* commandList) {
		D3D12_FEATURE_DATA_D3D12_OPTIONS5 caps = {};
		HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &caps, sizeof(caps));

		if (FAILED(hr) || caps.RaytracingTier < D3D12_RAYTRACING_TIER_1_0) return false;
		else return true; 
		
	}

	std::vector <ComPtr<ID3D12Resource>> Scratchs;
	std::vector <ComPtr<ID3D12Resource>> Results;

	ComPtr<ID3D12Resource> ResultTlas; 
	ComPtr<ID3D12Resource> InstanceDesc;


	ID3D12Resource* CreateBuffers(ID3D12Device5* device, UINT64 size, D3D12_RESOURCE_FLAGS flag, D3D12_RESOURCE_STATES state);
	std::pair<ID3D12Resource*, ID3D12Resource*> createBottomLevelAS(ID3D12Device5* Device, ID3D12GraphicsCommandList4* CmdList, ID3D12Resource* VB, Obj::LoadedMesh& Mesh);
	std::pair<ID3D12Resource*, std::pair<ID3D12Resource*, ID3D12Resource*>> createTopLevelAS(ID3D12Device5* Device, ID3D12GraphicsCommandList4* CmdList, ID3D12Resource* BottomLevelAS[2], uint64_t& Size);
	

};



