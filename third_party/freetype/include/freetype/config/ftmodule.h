/*
 * This file registers the FreeType modules compiled into the library.
 *
 * RingSeal 定制（issue #11）：上游完整模块表含 type1/cid/pfr/t42/winfnt/
 * pcf/bdf/sdf/svg/raster1 等位图与古董格式驱动，RingSeal 的字体面只有
 * 系统 TTF/OTF（Segoe UI、微软雅黑、FontAwesome solid）——裁剪为
 * TrueType/OpenType 光栅化最小集。升级 freetype 时须对照上游
 * include/freetype/config/ftmodule.h 重新核对本表。
 *
 * 配套裁剪：third_party/freetype/src/ 只 vendor 本表涉及的子目录
 * （autofit/base/cff/gzip/psaux/pshinter/psnames/sfnt/smooth/truetype）。
 * gzip 保留是因为 Windows 系统字体存在压缩表项的可能且 ftgzip 自带
 * 内嵌 zlib 无外部依赖；cff 保留是因为 OTF（CFF 轮廓）在系统字体里常见。
 *
 * 上游原始说明：If you use GNU make, this file IS NOT USED!  Instead, it
 * is created in the objects directory based on information from
 * `<topdir>/modules.cfg`.  Please read `docs/INSTALL.ANY` and
 * `docs/CUSTOMIZE` how to compile FreeType without GNU make.
 *
 */

FT_USE_MODULE( FT_Module_Class, autofit_module_class )
FT_USE_MODULE( FT_Driver_ClassRec, tt_driver_class )
FT_USE_MODULE( FT_Driver_ClassRec, cff_driver_class )
FT_USE_MODULE( FT_Module_Class, psaux_module_class )
FT_USE_MODULE( FT_Module_Class, psnames_module_class )
FT_USE_MODULE( FT_Module_Class, pshinter_module_class )
FT_USE_MODULE( FT_Module_Class, sfnt_module_class )
FT_USE_MODULE( FT_Renderer_Class, ft_smooth_renderer_class )

/* EOF */
