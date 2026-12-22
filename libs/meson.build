subdir('vkd3d-common')
subdir('vkd3d-shader')
subdir('vkd3d')
subdir('d3d12core')
subdir('d3d12')
if get_option('enable_qcdx_umd')
  if vkd3d_platform != 'windows'
    error('The QCDX D3D12 UMD requires Windows.')
  endif
  subdir('qcdx')
endif
