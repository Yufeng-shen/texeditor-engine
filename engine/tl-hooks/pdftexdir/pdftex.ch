% Copyright 1996-2026 Han The Thanh, <thanh@pdftex.org>
%
% This file is part of pdfTeX.
%
% pdfTeX is free software; you can redistribute it and/or modify
% it under the terms of the GNU General Public License as published by
% the Free Software Foundation; either version 2 of the License, or
% (at your option) any later version.
%
% pdfTeX is distributed in the hope that it will be useful,
% but WITHOUT ANY WARRANTY; without even the implied warranty of
% MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
% GNU General Public License for more details.
%
% You should have received a copy of the GNU General Public License along with
% this program.  If not, see <http://www.gnu.org/licenses/>.

@x tex.ch l.60 - tell weave we want the whole file
\let\maybe=\iffalse
@y 83
\let\maybe=\iftrue
@z

@x tex.ch l.76 - pdftex banner
@d banner==TeX_banner
@d banner_k==TeX_banner_k
@y
@d banner==pdfTeX_banner
@d banner_k==pdfTeX_banner
@z

@x tex.ch l.871 - TeXEditor non-fatal abort hook on jump_out during incremental retypeset
noreturn procedure jump_out;
begin
close_files_and_terminate;
do_final_end;
end;
@y
noreturn procedure jump_out;
begin
texeditor_on_jump_out;
close_files_and_terminate;
do_final_end;
end;
@z

@x pdftex.web l.3134 - TeXEditor source tag hook on get_avail
link(p):=null; {provide an oft-desired initialization of the new node}
@!stat incr(dyn_used);@+tats@;{maintain statistics}
get_avail:=p;
@y
link(p):=null; {provide an oft-desired initialization of the new node}
@!stat incr(dyn_used);@+tats@;{maintain statistics}
texeditor_src_tag_get_avail(p);
get_avail:=p;
@z

@x pdftex.web l.3151 - TeXEditor source tag hook on fast_get_avail
@d fast_get_avail(#)==@t@>@;@/
  begin #:=avail; {avoid |get_avail| if possible, to save time}
  if #=null then #:=get_avail
  else  begin avail:=link(#); link(#):=null;
    @!stat incr(dyn_used);@+tats@/
    end;
  end
@y
@d fast_get_avail(#)==@t@>@;@/
  begin #:=avail; {avoid |get_avail| if possible, to save time}
  if #=null then #:=get_avail
  else  begin avail:=link(#); link(#):=null;
    @!stat incr(dyn_used);@+tats@/
    texeditor_src_tag_get_avail(#);
    end;
  end
@z

@x pdftex.web l.3230 - TeXEditor source tag hook on get_node
@<Initialize bigger nodes with {\sl Sync\TeX} information@>;
get_node:=r;
@y
@<Initialize bigger nodes with {\sl Sync\TeX} information@>;
texeditor_src_tag_get_node(r, s);
get_node:=r;
@z

@x pdftex.web l.3541 - TeXEditor source tag hook on new_ligature
begin p:=get_node(small_node_size); type(p):=ligature_node;
font(lig_char(p)):=f; character(lig_char(p)):=c; lig_ptr(p):=q;
subtype(p):=0; new_ligature:=p;
@y
begin p:=get_node(small_node_size); type(p):=ligature_node;
font(lig_char(p)):=f; character(lig_char(p)):=c; lig_ptr(p):=q;
subtype(p):=0; texeditor_src_tag_new_ligature(p, q); new_ligature:=p;
@z

@x pdftex.web l.4620 - TeXEditor source tag hook on copy_node_list
while words>0 do
  begin decr(words); mem[r+words]:=mem[p+words];
  end
@y
while words>0 do
  begin decr(words); mem[r+words]:=mem[p+words];
  end;
texeditor_src_tag_copy_node(r, p)
@z

% See also tex.ch l.1204, etex.ch l.2226. Not sure what's going on here.
@x pdftex.web l.28025 - restore e-TeX last_node_type removed in tex.ch
last_glue:=max_halfword; last_penalty:=0; last_kern:=0;
@y
last_glue:=max_halfword; last_penalty:=0; last_kern:=0;
last_node_type:=-1;
@z

@x tex.ch l.1228 - table sizes [see also pdftex.web l.5194]
@d frozen_null_font=frozen_control_sequence+11
  {permanent `\.{\\nullfont}'}
@y
@d frozen_null_font=frozen_control_sequence+12+prim_size
  {permanent `\.{\\nullfont}'}
@z

@x tex.ch l.1274 - web2c, then e-TeX, then pdftex integer parameters
@d int_pars=web2c_int_pars {total number of integer parameters}
@#
@d etex_int_base=tex_int_pars {base for \eTeX's integer parameters}
@y
@d pdftex_first_integer_code = web2c_int_pars {base for \pdfTeX's integer parameters}
@z

@x pdftex.web l.8262 - TeXEditor source tag hook on end_token_list
pop_input;
@y
texeditor_src_tag_end_token_list;
pop_input;
@z

@x pdftex.web l.8513 - TeXEditor source tag hook on get_next
begin restart: cur_cs:=0;
if state<>token_list then
@<Input from external file, |goto restart| if no input found@>
else @<Input from token list, |goto restart| if end of list or
  if a parameter needs to be expanded@>;
@<If an alignment entry has just ended, take appropriate action@>;
exit:end;
@y
begin restart: cur_cs:=0;
texeditor_src_tag_get_next_start;
if state<>token_list then
@<Input from external file, |goto restart| if no input found@>
else @<Input from token list, |goto restart| if end of list or
  if a parameter needs to be expanded@>;
@<If an alignment entry has just ended, take appropriate action@>;
texeditor_src_tag_get_next_end;
exit:end;
@z

@x pdftex.web l.8533 - TeXEditor source tag hook on switch
  begin
    { Use |k| instead of |loc| for type correctness. }
    k := loc;
    cur_chr := read_buffer (k);
@y
  begin
    texeditor_src_tag_on_switch;
    { Use |k| instead of |loc| for type correctness. }
    k := loc;
    cur_chr := read_buffer (k);
@z

@x pdftex.web l.8995 - TeXEditor preserve source tag across expandafter
@<Expand the token after...@>=
begin get_token; t:=cur_tok; get_token;
if cur_cmd>max_command then expand@+else back_input;
cur_tok:=t; back_input;
end
@y
@<Expand the token after...@>=
begin get_token; t:=cur_tok;
texeditor_src_tag_exp_begin;
get_token;
if cur_cmd>max_command then expand@+else back_input;
cur_tok:=t; back_input;
texeditor_src_tag_exp_end;
end
@z

@x pdftex.web l.9198 - TeXEditor track nested expansion inside get_x_token for C_0 capture
if cur_cmd>=call then
  if cur_cmd<end_template then macro_call
  else  begin cur_cs:=frozen_endv; cur_cmd:=endv;
    goto done; {|cur_chr=null_list|}
    end
else expand;
@y
if cur_cmd>=call then
  if cur_cmd<end_template then
    begin texeditor_gxt_nested_begin; macro_call; texeditor_gxt_nested_end; end
  else  begin cur_cs:=frozen_endv; cur_cmd:=endv;
    goto done; {|cur_chr=null_list|}
    end
else
  begin texeditor_gxt_nested_begin; expand; texeditor_gxt_nested_end; end;
@z

@x pdftex.web l.9343 - TeXEditor source tag hook on macro_call
begin save_scanner_status:=scanner_status; save_warning_index:=warning_index;
warning_index:=cur_cs; ref_count:=cur_chr; r:=link(ref_count); n:=0;
@y
begin save_scanner_status:=scanner_status; save_warning_index:=warning_index;
texeditor_src_tag_macro_call;
warning_index:=cur_cs; ref_count:=cur_chr; r:=link(ref_count); n:=0;
@z

@x pdftex.web l.9360 - TeXEditor register the macro frame once its token list is on the input stack
begin_token_list(ref_count,macro); name:=warning_index; loc:=link(r);
@y
begin_token_list(ref_count,macro); name:=warning_index; loc:=link(r);
texeditor_src_tag_macro_frame;
@z

@x pdftex.web l.9495 - TeXEditor preserve token source tags on parameter backtrack copy
    repeat store_new_token(info(t)); incr(m); u:=link(t); v:=s;
@y
    repeat store_new_token(info(t)); texeditor_src_tag_copy_token(p, t); incr(m); u:=link(t); v:=s;
@z

@x pdftex.web l.10781 - TeXEditor preserve token source tags when copying a token list (\the\toks)
  while r<>null do
    begin fast_store_new_token(info(r)); r:=link(r);
    end;
@y
  while r<>null do
    begin fast_store_new_token(info(r)); texeditor_src_tag_copy_token(p, r); r:=link(r);
    end;
@z

% start of tex.pch
@x (MLTeX) l.12945
      begin i := char_tag(char_info(f)(c));
@y
      begin i := char_tag(orig_char_info(f)(c));
@z

@x pdftex.web l.13563 - TeXEditor source tag hook on new_character
    begin p:=get_avail; font(p):=f; character(p):=qi(c);
    new_character:=p; return;
@y
    begin p:=get_avail; font(p):=f; character(p):=qi(c);
    texeditor_src_tag_new_char(p);
    new_character:=p; return;
@z

@x (MLTeX) l.14640
@d is_valid_char(#)==((font_bc[f] <= #) and (# <= font_ec[f]) and
                      char_exists(char_info(f)(#)))
@y
@d is_valid_char(#)==((font_bc[f] <= #) and (# <= font_ec[f]) and
                      char_exists(orig_char_info(f)(#)))
@z

@x (MLTeX) l.14678
function get_charwidth(f: internal_font_number; c: eight_bits): scaled;
begin
    if is_valid_char(c) then
        get_charwidth := char_width(f)(char_info(f)(c))
    else
        get_charwidth := 0;
end;

function get_charheight(f: internal_font_number; c: eight_bits): scaled;
begin
    if is_valid_char(c) then
        get_charheight := char_height(f)(height_depth(char_info(f)(c)))
    else
        get_charheight := 0;
end;

function get_chardepth(f: internal_font_number; c: eight_bits): scaled;
begin
    if is_valid_char(c) then
        get_chardepth := char_depth(f)(height_depth(char_info(f)(c)))
    else
        get_chardepth := 0;
end;
@y
function get_charwidth(f: internal_font_number; c: eight_bits): scaled;
begin
    if is_valid_char(c) then
        get_charwidth := char_width(f)(orig_char_info(f)(c))
    else
        get_charwidth := 0;
end;

function get_charheight(f: internal_font_number; c: eight_bits): scaled;
begin
    if is_valid_char(c) then
        get_charheight := char_height(f)(height_depth(orig_char_info(f)(c)))
    else
        get_charheight := 0;
end;

function get_chardepth(f: internal_font_number; c: eight_bits): scaled;
begin
    if is_valid_char(c) then
        get_chardepth := char_depth(f)(height_depth(orig_char_info(f)(c)))
    else
        get_chardepth := 0;
end;
@z

@x pdftex.web l.15492 - TeXEditor disable object streams in virtual PDF mode
        if ((fixed_pdf_major_version > 1) or (fixed_pdf_minor_version >= 5))
            and (fixed_pdf_objcompresslevel > 0) then
            pdf_os_enable := true
@y
        if texeditor_is_pdf_mode <> 0 then begin
            pdf_os_enable := false;
            fixed_pdf_objcompresslevel := 0;
        end else if ((fixed_pdf_major_version > 1) or (fixed_pdf_minor_version >= 5))
            and (fixed_pdf_objcompresslevel > 0) then
            pdf_os_enable := true
@z

@x pdftex.web l.15532 - TeXEditor virtualize ensure_pdf_open in PDF mode
    if fixed_pdf_draftmode = 0 then
        while not b_open_out(pdf_file) do
            prompt_file_name("file name for output",".pdf");
    output_file_name := b_make_name_string(pdf_file);
@y
    if texeditor_is_pdf_mode <> 0 then
        texeditor_pdf_on_ensure_open
    else if fixed_pdf_draftmode = 0 then
        while not b_open_out(pdf_file) do
            prompt_file_name("file name for output",".pdf");
    output_file_name := b_make_name_string(pdf_file);
@z

@x pdftex.web l.16897 - TeXEditor record PDF object relative offset in virtual/delta buffer
        pdf_os_objoff[pdf_os_objidx] := pdf_ptr;
    end else begin
        obj_offset(i) := pdf_offset;
        obj_os_idx(i) := -1; {mark it as not included in object stream}
    end;
@y
        pdf_os_objoff[pdf_os_objidx] := pdf_ptr;
    end else begin
        obj_offset(i) := pdf_offset;
        obj_os_idx(i) := -1; {mark it as not included in object stream}
        if texeditor_is_pdf_mode <> 0 then
            texeditor_pdf_record_obj(i, pdf_offset);
    end;
@z


@x (MLTeX) l.17413
label reswitch, move_past, fin_rule, next_p;
@y
label reswitch, move_past, fin_rule, next_p, found, continue;
@z

@x (MLTeX) l.17462
  if is_valid_char(c) then
      output_one_char(c)
  else
      char_warning(f, c);
  cur_h:=cur_h+char_width(f)(char_info(f)(c));
@y
  if is_valid_char(c) then begin
      output_one_char(c);
      cur_h:=cur_h+char_width(f)(char_info(f)(c));
      goto continue;
  end;
  if mltex_enabled_p then
    @<(\pdfTeX) Output a substitution, |goto continue| if not possible@>;
continue:
@z

@x pdftex.web l.19182 - TeXEditor pin/record PDF Page object ID across delta updates
    @<Calculate page dimensions and margins@>;
    pdf_last_page := get_obj(obj_type_page, total_pages + 1, 0);
    obj_aux(pdf_last_page) := 1; {mark that this page has been created}
@y
    @<Calculate page dimensions and margins@>;
    if (texeditor_pdf_in_delta_mode <> 0) and
       (texeditor_pdf_get_page_obj_id(total_pages + 1) > 0) then
        pdf_last_page := texeditor_pdf_get_page_obj_id(total_pages + 1)
    else begin
        pdf_last_page := get_obj(obj_type_page, total_pages + 1, 0);
        texeditor_pdf_set_page_obj_id(total_pages + 1, pdf_last_page);
    end;
    obj_aux(pdf_last_page) := 1; {mark that this page has been created}
@z

@x pdftex.web l.19230 - TeXEditor preserve xform attr tokens in virtual PDF mode
if obj_xform_attr(pdf_cur_form) <> null then begin
    pdf_print_toks_ln(obj_xform_attr(pdf_cur_form));
    delete_toks(obj_xform_attr(pdf_cur_form));
end;
@y
if obj_xform_attr(pdf_cur_form) <> null then begin
    pdf_print_toks_ln(obj_xform_attr(pdf_cur_form));
    if texeditor_is_pdf_mode = 0 then
        delete_toks(obj_xform_attr(pdf_cur_form));
end;
@z

@x pdftex.web l.19303 - TeXEditor preserve xform resource tokens in virtual PDF mode
    if obj_xform_resources(pdf_cur_form) <> null then begin
        pdf_print_toks_ln(obj_xform_resources(pdf_cur_form));
        delete_toks(obj_xform_resources(pdf_cur_form));
    end;
@y
    if obj_xform_resources(pdf_cur_form) <> null then begin
        pdf_print_toks_ln(obj_xform_resources(pdf_cur_form));
        if texeditor_is_pdf_mode = 0 then
            delete_toks(obj_xform_resources(pdf_cur_form));
    end;
@z

@x pdftex.web l.19415 - TeXEditor pin/record Parent Pages node across delta updates (P mod 6 == 1)
@ @<Generate parent pages object@>=
if total_pages mod pages_tree_kids_max = 1 then begin
    pdf_create_obj(obj_type_pages, pages_tree_kids_max);
    pdf_last_pages := obj_ptr;
end;
pdf_indirect_ln("Parent", pdf_last_pages)
@y
@ @<Generate parent pages object@>=
if (texeditor_pdf_in_delta_mode <> 0) and
   (texeditor_pdf_get_page_parent_id(total_pages) > 0) then
    pdf_indirect_ln("Parent", texeditor_pdf_get_page_parent_id(total_pages))
else begin
    if total_pages mod pages_tree_kids_max = 1 then begin
        pdf_create_obj(obj_type_pages, pages_tree_kids_max);
        pdf_last_pages := obj_ptr;
    end;
    texeditor_pdf_set_page_parent_id(total_pages, pdf_last_pages);
    pdf_indirect_ln("Parent", pdf_last_pages);
end
@z

@x pdftex.web l.19456 - TeXEditor preserve pdf_obj tokens in virtual PDF mode
    s := tokens_to_string(obj_obj_data(n));
    delete_toks(obj_obj_data(n));
    if obj_obj_is_stream(n) > 0 then begin
        pdf_begin_dict(n, 0);
        if obj_obj_stream_attr(n) <> null then begin
            pdf_print_toks_ln(obj_obj_stream_attr(n));
            delete_toks(obj_obj_stream_attr(n));
        end;
@y
    s := tokens_to_string(obj_obj_data(n));
    if texeditor_is_pdf_mode = 0 then
        delete_toks(obj_obj_data(n));
    if obj_obj_is_stream(n) > 0 then begin
        pdf_begin_dict(n, 0);
        if obj_obj_stream_attr(n) <> null then begin
            pdf_print_toks_ln(obj_obj_stream_attr(n));
            if texeditor_is_pdf_mode = 0 then
                delete_toks(obj_obj_stream_attr(n));
        end;
@z

@x pdftex.web l.19821 - TeXEditor before ship_out hook + quiet PDF shipout in worker mode
@p procedure ship_out(p:pointer); {output the box |p|}
begin
    fix_pdfoutput;
    if pdf_output > 0 then
        pdf_ship_out(p, true)
    else
        dvi_ship_out(p);
end;
@y
@p procedure ship_out(p:pointer); {output the box |p|}
var saved_selector: 0..21;
begin
    if texeditor_before_shipout(p) <> 0 then return;
    fix_pdfoutput;
    if pdf_output > 0 then begin
        saved_selector := selector;
        if texeditor_is_pdf_mode <> 0 then
            selector := no_print;
        pdf_ship_out(p, true);
        selector := saved_selector;
    end else
        dvi_ship_out(p);
end;
@z

@x pdftex.web l.19996 - TeXEditor capture finalized in-process PDF metadata without disk close
    libpdffinish;
    if fixed_pdf_draftmode = 0 then b_close(pdf_file)
    else pdf_warning(0, "\pdfdraftmode enabled, not changing output pdf", true, true)
@y
    if texeditor_is_pdf_mode <> 0 then
        texeditor_after_finish_pdf(root, pdf_save_offset, sys_obj_ptr)
    else begin
        libpdffinish;
        if fixed_pdf_draftmode = 0 then b_close(pdf_file)
        else pdf_warning(0, "\pdfdraftmode enabled, not changing output pdf", true, true);
    end
@z

@x pdftex.web l.20253 - TeXEditor preserve pdf_names_toks across C_0/C_P rebuilds
    if pdf_names_toks <> null then begin
        pdf_print_toks_ln(pdf_names_toks);
        delete_toks(pdf_names_toks);
    end;
@y
    if pdf_names_toks <> null then begin
        pdf_print_toks_ln(pdf_names_toks);
        if texeditor_is_pdf_mode = 0 then
            delete_toks(pdf_names_toks);
    end;
@z

@x pdftex.web l.20319 - TeXEditor preserve pdf_catalog_toks across rebuilds
if pdf_catalog_toks <> null then begin
    pdf_print_toks_ln(pdf_catalog_toks);
    delete_toks(pdf_catalog_toks);
end;
@y
if pdf_catalog_toks <> null then begin
    pdf_print_toks_ln(pdf_catalog_toks);
    if texeditor_is_pdf_mode = 0 then
        delete_toks(pdf_catalog_toks);
end;
@z

@x pdftex.web l.20356 - TeXEditor preserve pdf_info_toks across rebuilds
        flush_str(s);
        delete_toks(pdf_info_toks);
@y
        flush_str(s);
        if texeditor_is_pdf_mode = 0 then
            delete_toks(pdf_info_toks);
@z

@x pdftex.web l.20449 - TeXEditor preserve pdf_trailer_toks across rebuilds (XRef stream)
if pdf_trailer_toks <> null then begin
    pdf_print_toks_ln(pdf_trailer_toks);
    delete_toks(pdf_trailer_toks);
end;
@y
if pdf_trailer_toks <> null then begin
    pdf_print_toks_ln(pdf_trailer_toks);
    if texeditor_is_pdf_mode = 0 then
        delete_toks(pdf_trailer_toks);
end;
@z

@x pdftex.web l.20485 - TeXEditor preserve pdf_trailer_toks across rebuilds (trailer)
    if pdf_trailer_toks <> null then begin
        pdf_print_toks_ln(pdf_trailer_toks);
        delete_toks(pdf_trailer_toks);
    end;
@y
    if pdf_trailer_toks <> null then begin
        pdf_print_toks_ln(pdf_trailer_toks);
        if texeditor_is_pdf_mode = 0 then
            delete_toks(pdf_trailer_toks);
    end;
@z

@x pdftex.web l.22302 - TeXEditor clean_box: save tag context and keep math field source tags
begin case math_type(p) of
math_char: begin cur_mlist:=new_noad; mem[nucleus(cur_mlist)]:=mem[p];
  end;
@y
begin texeditor_src_tag_clean_box_begin;
case math_type(p) of
math_char: begin cur_mlist:=new_noad; mem[nucleus(cur_mlist)]:=mem[p];
  texeditor_src_tag_copy_field(nucleus(cur_mlist), p);
  end;
@z

@x pdftex.web l.22319 - TeXEditor clean_box: restore tag context of the enclosing noad
@<Simplify a trivial box@>;
clean_box:=x;
end;
@y
@<Simplify a trivial box@>;
texeditor_src_tag_clean_box_end;
clean_box:=x;
end;
@z

@x pdftex.web l.22418 - TeXEditor mlist_to_hlist begin
begin mlist:=cur_mlist; penalties:=mlist_penalties;
style:=cur_style; {tuck global parameters away as local variables}
@y
begin texeditor_src_tag_mlist_begin;
mlist:=cur_mlist; penalties:=mlist_penalties;
style:=cur_style; {tuck global parameters away as local variables}
@z

@x pdftex.web l.22426 - TeXEditor mlist_to_hlist end
@<Make a second pass over the mlist, removing all noads and inserting the
  proper spacing and penalties@>;
end;
@y
@<Make a second pass over the mlist, removing all noads and inserting the
  proper spacing and penalties@>;
texeditor_src_tag_mlist_end;
end;
@z

@x pdftex.web l.22433 - TeXEditor source tag hook on mlist_to_hlist
@<Process node-or-noad...@>=
begin @<Do first-pass processing based on |type(q)|; |goto done_with_noad|
@y
@<Process node-or-noad...@>=
begin texeditor_src_tag_mlist_enter(q);
@<Do first-pass processing based on |type(q)|; |goto done_with_noad|
@z

@x pdftex.web l.22727 - TeXEditor math role tags for fraction numerator & denominator
@ @<Create equal-width boxes |x| and |z| for the numerator and denom...@>=
x:=clean_box(numerator(q),num_style(cur_style));
z:=clean_box(denominator(q),denom_style(cur_style));
@y
@ @<Create equal-width boxes |x| and |z| for the numerator and denom...@>=
texeditor_math_next_role(4);
x:=clean_box(numerator(q),num_style(cur_style));
texeditor_math_next_role(5);
z:=clean_box(denominator(q),denom_style(cur_style));
@z

@x pdftex.web l.22837 - TeXEditor math role tags for op limits and nucleus
@<Construct a box with limits above and below it...@>=
begin x:=clean_box(supscr(q),sup_style(cur_style));
y:=clean_box(nucleus(q),cur_style);
z:=clean_box(subscr(q),sub_style(cur_style));
@y
@<Construct a box with limits above and below it...@>=
begin texeditor_math_next_role(8);
x:=clean_box(supscr(q),sup_style(cur_style));
texeditor_math_next_role(10);
y:=clean_box(nucleus(q),cur_style);
texeditor_math_next_role(9);
z:=clean_box(subscr(q),sub_style(cur_style));
@z

@x pdftex.web l.23042 - TeXEditor math role tag for subscript
@<Construct a subscript box |x| when there is no superscript@>=
begin x:=clean_box(subscr(q),sub_style(cur_style));
@y
@<Construct a subscript box |x| when there is no superscript@>=
begin texeditor_math_next_role(3);
x:=clean_box(subscr(q),sub_style(cur_style));
@z

@x pdftex.web l.23054 - TeXEditor math role tag for superscript
@<Construct a superscript box |x|@>=
begin x:=clean_box(supscr(q),sup_style(cur_style));
@y
@<Construct a superscript box |x|@>=
begin texeditor_math_next_role(2);
x:=clean_box(supscr(q),sup_style(cur_style));
@z

@x pdftex.web l.23071 - TeXEditor math role tag for combined subscript
@<Construct a sub/superscript combination box |x|...@>=
begin y:=clean_box(subscr(q),sub_style(cur_style));
@y
@<Construct a sub/superscript combination box |x|...@>=
begin texeditor_math_next_role(3);
y:=clean_box(subscr(q),sub_style(cur_style));
@z

@x pdftex.web l.23126 - TeXEditor tag left/right delimiter noads in Pass 2
fraction_noad: s:=fraction_noad_size;
left_noad,right_noad: t:=make_left_right(q,style,max_d,max_h);
style_node: @<Change the current style and |goto delete_q|@>;
@y
fraction_noad: s:=fraction_noad_size;
left_noad,right_noad: begin texeditor_src_tag_mlist_enter(q);
  t:=make_left_right(q,style,max_d,max_h);
  end;
style_node: @<Change the current style and |goto delete_q|@>;
@z

@x pdftex.web l.23418 - TeXEditor track halign nesting stack
info(p+4):=cur_head; link(p+4):=cur_tail;
info(p+5):=cur_pre_head; link(p+5):=cur_pre_tail;
align_ptr:=p;
cur_head:=get_avail;
@y
info(p+4):=cur_head; link(p+4):=cur_tail;
info(p+5):=cur_pre_head; link(p+5):=cur_pre_tail;
align_ptr:=p;
texeditor_src_tag_align_push;
cur_head:=get_avail;
@z

@x pdftex.web l.23434 - TeXEditor pop halign nesting stack
cur_align:=info(p); align_ptr:=link(p);
free_node(p,align_stack_node_size);
end;
@y
cur_align:=info(p); align_ptr:=link(p);
texeditor_src_tag_align_pop;
free_node(p,align_stack_node_size);
end;
@z

@x pdftex.web l.23803 - TeXEditor tag halign cell box with TEXEDITOR_ROLE_CELL
begin if mode=-hmode then
  begin adjust_tail:=cur_tail; pre_adjust_tail:=cur_pre_tail;
  u:=hpack(link(head),natural); w:=width(u);
  cur_tail:=adjust_tail; adjust_tail:=null;
  cur_pre_tail:=pre_adjust_tail; pre_adjust_tail:=null;
  end
@y
begin if mode=-hmode then
  begin adjust_tail:=cur_tail; pre_adjust_tail:=cur_pre_tail;
  u:=hpack(link(head),natural); w:=width(u);
  texeditor_src_tag_align_cell(u);
  cur_tail:=adjust_tail; adjust_tail:=null;
  cur_pre_tail:=pre_adjust_tail; pre_adjust_tail:=null;
  end
@z

@x pdftex.web l.26333 - TeXEditor snapshot word source tags before hyphenate reconstitutes
q:=link(hb); link(hb):=null; r:=link(ha); link(ha):=null; bchar:=hyf_bchar;
@y
q:=link(hb); link(hb):=null; r:=link(ha); link(ha):=null; bchar:=hyf_bchar;
texeditor_src_tag_hyph_save(ha, r);
@z

@x pdftex.web l.26482 - TeXEditor preserve source tags when reconstituting hu[0] and hu[j]
  while p>null do
    begin append_charnode_to_t(character(p)); p:=link(p);
    end;
  end
else if cur_l<non_char then append_charnode_to_t(cur_l);
@y
  while p>null do
    begin append_charnode_to_t(character(p));
    texeditor_src_tag_copy_token(t, p);
    p:=link(p);
    end;
  end
else if cur_l<non_char then
  begin append_charnode_to_t(cur_l);
  texeditor_src_tag_hyph_apply(t, j);
  end;
@z

@x pdftex.web l.26568 - TeXEditor preserve source tag for lig_stack hu[j+1] in reconstitute
    else begin p:=get_avail; lig_ptr(lig_stack):=p;
      character(p):=qi(hu[j+1]); font(p):=hf;
      end;
@y
    else begin p:=get_avail; lig_ptr(lig_stack):=p;
      character(p):=qi(hu[j+1]); font(p):=hf;
      texeditor_src_tag_hyph_apply(p, j+1);
      end;
@z

@x pdftex.web l.26582 - TeXEditor preserve source tag for appended hu[j+1] in reconstitute
  else begin append_charnode_to_t(cur_r); incr(j); set_cur_r;
    end;
@y
  else begin append_charnode_to_t(cur_r);
    texeditor_src_tag_hyph_apply(t, j+1);
    incr(j); set_cur_r;
    end;
@z

@x pdftex.web l.26654 - TeXEditor tag temporary discretionary hyphen without clobbering hu[i]
if hyf_node<>null then
  begin incr(i); c:=hu[i]; hu[i]:=hyf_char; free_avail(hyf_node);
  end;
@y
if hyf_node<>null then
  begin incr(i); c:=hu[i]; hu[i]:=hyf_char;
  texeditor_src_tag_hyph_push_hyphen(i);
  free_avail(hyf_node);
  end;
@z

@x pdftex.web l.26666 - TeXEditor restore hu[i] source tag after pre_break reconstitution
if hyf_node<>null then
  begin hu[i]:=c; {restore the character in the hyphen position}
@y
if hyf_node<>null then
  begin texeditor_src_tag_hyph_pop_hyphen(i);
  hu[i]:=c; {restore the character in the hyphen position}
@z

@x pdftex.web l.28624 - TeXEditor hook after default output routine
ship_out(box(255)); box(255):=null;
end
@y
ship_out(box(255)); box(255):=null;
texeditor_after_output;
end
@z

@x pdftex.web l.28667 - TeXEditor hook after user output routine (before next page build_page)
pop_nest; build_page;
@y
pop_nest; texeditor_after_output; build_page;
@z

@x pdftex.web l.28756 - TeXEditor mark top-level main_control big_switch for C_0 capture
big_switch: get_x_token;@/
@y
big_switch: texeditor_big_switch_enter; get_x_token; texeditor_big_switch_leave;@/
@z

@x pdftex.web l.30765 - TeXEditor tag the math_char field filled by scan_math
math_type(p):=math_char; character(p):=qi(c mod 256);
if (c>=var_code)and fam_in_range then fam(p):=cur_fam
else fam(p):=(c div 256) mod 16;
exit:end;
@y
math_type(p):=math_char; character(p):=qi(c mod 256);
if (c>=var_code)and fam_in_range then fam(p):=cur_fam
else fam(p):=(c div 256) mod 16;
texeditor_src_tag_field(p);
exit:end;
@z

@x pdftex.web l.30816 - TeXEditor tag the nucleus field created by set_math_char
else  begin p:=new_noad; math_type(nucleus(p)):=math_char;
  character(nucleus(p)):=qi(c mod 256);
@y
else  begin p:=new_noad; math_type(nucleus(p)):=math_char;
  texeditor_src_tag_field(nucleus(p));
  character(nucleus(p)):=qi(c mod 256);
@z

@x pdftex.web l.31196 - TeXEditor keep the tag when a braced single Ord collapses into its field
      begin mem[saved(0)].hh:=mem[nucleus(p)].hh;
      free_node(p,noad_size);
@y
      begin mem[saved(0)].hh:=mem[nucleus(p)].hh;
      texeditor_src_tag_copy_field(saved(0), nucleus(p));
      free_node(p,noad_size);
@z

@x pdftex.web l.31760 - TeXEditor preserve macro frame and last_cs across futurelet
  else  begin get_token; q:=cur_tok; get_token; back_input;
    cur_tok:=q; back_input; {look ahead, then back up}
    end; {note that |back_input| doesn't affect |cur_cmd|, |cur_chr|}
@y
  else  begin get_token; q:=cur_tok;
    texeditor_src_tag_futurelet_begin;
    get_token; back_input;
    cur_tok:=q; back_input; {look ahead, then back up}
    texeditor_src_tag_futurelet_end;
    end; {note that |back_input| doesn't affect |cur_cmd|, |cur_chr|}
@z

% this @x code is modified from tex.web by tex.ch.
@x tex.ch l.3447 - omit block if pdf_font_step[f] nonzero; preserve indentation
    begin if s>0 then
      begin if s=font_size[f] then goto common_ending;
      end
    else begin arith_error:=false;
      if font_size[f]=xn_over_d(font_dsize[f],-s,1000)
      then if not arith_error
        then goto common_ending;
      end;
    end
@y
  begin {preserved}
  if pdf_font_step[f] = 0 then begin
    if s>0 then
      begin if s=font_size[f] then goto common_ending;
      end
    else begin arith_error:=false;
      if font_size[f]=xn_over_d(font_dsize[f],-s,1000)
      then if not arith_error
        then goto common_ending;
      end;
    end
  end
@z

@x tex.ch l.3989 - more things to dump
param_base:=xmalloc_array(integer, font_max);

undump_things(font_check[null_font], font_ptr+1-null_font);
@y
param_base:=xmalloc_array(integer, font_max);

pdf_char_used:=xmalloc_array(char_used_array, font_max);
pdf_font_size:=xmalloc_array(scaled, font_max);
pdf_font_num:=xmalloc_array(integer, font_max);
pdf_font_map:=xmalloc_array(fm_entry_ptr, font_max);
pdf_font_type:=xmalloc_array(eight_bits, font_max);
pdf_font_attr:=xmalloc_array(str_number, font_max);
pdf_font_blink:=xmalloc_array(internal_font_number, font_max);
pdf_font_elink:=xmalloc_array(internal_font_number, font_max);
pdf_font_has_space_char:=xmalloc_array(boolean, font_max);
pdf_font_stretch:=xmalloc_array(integer, font_max);
pdf_font_shrink:=xmalloc_array(integer, font_max);
pdf_font_step:=xmalloc_array(integer, font_max);
pdf_font_expand_ratio:=xmalloc_array(integer, font_max);
pdf_font_auto_expand:=xmalloc_array(boolean, font_max);
pdf_font_lp_base:=xmalloc_array(integer, font_max);
pdf_font_rp_base:=xmalloc_array(integer, font_max);
pdf_font_ef_base:=xmalloc_array(integer, font_max);
pdf_font_kn_bs_base:=xmalloc_array(integer, font_max);
pdf_font_st_bs_base:=xmalloc_array(integer, font_max);
pdf_font_sh_bs_base:=xmalloc_array(integer, font_max);
pdf_font_kn_bc_base:=xmalloc_array(integer, font_max);
pdf_font_kn_ac_base:=xmalloc_array(integer, font_max);
vf_packet_base:=xmalloc_array(integer, font_max);
vf_default_font:=xmalloc_array(internal_font_number, font_max);
vf_local_font_num:=xmalloc_array(internal_font_number, font_max);
vf_e_fnts:=xmalloc_array(integer, font_max);
vf_i_fnts:=xmalloc_array(internal_font_number, font_max);
pdf_font_nobuiltin_tounicode:=xmalloc_array(boolean, font_max);

for font_k := font_base to font_max do begin
    for k := 0 to 31 do
        pdf_char_used[font_k, k] := 0;
    pdf_font_size[font_k] := 0;
    pdf_font_num[font_k] := 0;
    pdf_font_map[font_k] := 0;
    pdf_font_type[font_k] := new_font_type;
    pdf_font_attr[font_k] := "";
    pdf_font_blink[font_k] := null_font;
    pdf_font_elink[font_k] := null_font;
    pdf_font_has_space_char[font_k] := false;
    pdf_font_stretch[font_k] := null_font;
    pdf_font_shrink[font_k] := null_font;
    pdf_font_step[font_k] := 0;
    pdf_font_expand_ratio[font_k] := 0;
    pdf_font_auto_expand[font_k] := false;
    pdf_font_lp_base[font_k] := 0;
    pdf_font_rp_base[font_k] := 0;
    pdf_font_ef_base[font_k] := 0;
    pdf_font_kn_bs_base[font_k] := 0;
    pdf_font_st_bs_base[font_k] := 0;
    pdf_font_sh_bs_base[font_k] := 0;
    pdf_font_kn_bc_base[font_k] := 0;
    pdf_font_kn_ac_base[font_k] := 0;
    pdf_font_nobuiltin_tounicode[font_k] := false;
end;

make_pdftex_banner;
undump_things(font_check[null_font], font_ptr+1-null_font);
@z

@x tex.ch l.4196 - more bounds to set
  setup_bound_var (0)('hash_extra')(hash_extra);
  setup_bound_var (10000)('expand_depth')(expand_depth);

@y
  setup_bound_var (0)('hash_extra')(hash_extra);
  setup_bound_var (10000)('expand_depth')(expand_depth);
  setup_bound_var (72)('pk_dpi')(pk_dpi);
@z

@x tex.ch l.4229 - more constants to check
  const_chk (hash_extra);
  if error_line > ssup_error_line then error_line := ssup_error_line;
@y
  const_chk (hash_extra);
  const_chk (obj_tab_size);
  const_chk (pdf_mem_size);
  const_chk (dest_names_size);
  const_chk (pk_dpi);
  if error_line > ssup_error_line then error_line := ssup_error_line;
@z

@x tex.ch l.4238 - more arrays to xmalloc
  line_stack:=xmalloc_array (integer, max_in_open);
@y
  line_stack:=xmalloc_array (integer, max_in_open);
  eof_seen:=xmalloc_array (boolean, max_in_open);
  grp_stack:=xmalloc_array (save_pointer, max_in_open);
  if_stack:=xmalloc_array (pointer, max_in_open);
@z

@x tex.ch l.4245 - still more arrays to xmalloc
  hyph_link :=xmalloc_array (hyph_pointer, hyph_size);
@y
  hyph_link :=xmalloc_array (hyph_pointer, hyph_size);
  obj_tab:=xmalloc_array (obj_entry, inf_obj_tab_size); {will grow dynamically}
  pdf_mem:=xmalloc_array (integer, inf_pdf_mem_size); {will grow dynamically}
  dest_names:=xmalloc_array (dest_name_entry, inf_dest_names_size); {will grow dynamically}
  pdf_op_buf:=xmalloc_array (eight_bits, pdf_op_buf_size);
  pdf_os_buf:=xmalloc_array (eight_bits, inf_pdf_os_buf_size); {will grow dynamically}
  pdf_os_objnum:=xmalloc_array (integer, pdf_os_max_objs);
  pdf_os_objoff:=xmalloc_array (integer, pdf_os_max_objs);
@z

@x pdftex.web l.33407 - TeXEditor main_control hook
main_control; {come to life}
@y
texeditor_main_control; {come to life}
@z

@x pdftex.web l.33427 - TeXEditor expose texeditor_finish_pdf_proc
@<Last-minute...@>=
@y
@<Last-minute...@>=
procedure texeditor_finish_pdf_proc;
label done, done1;
var a, b, c, i, j, k, l: integer; {all-purpose index}
    is_root: boolean; {|pdf_last_pages| is root of Pages tree?}
    is_names: boolean; {flag for name tree output: is it Names or Kids?}
    root, outlines, threads, names_tree, dests: integer;
    xref_offset_width, names_head, names_tail: integer;
    saved_selector: 0..21;
begin
    saved_selector := selector;
    if texeditor_is_pdf_mode <> 0 then
        selector := no_print;
    @<Finish the PDF file@>;
    selector := saved_selector;
end;

@z

@x pdftex.web l.33429 - TeXEditor simplify close_files_and_terminate locals moved to texeditor_finish_pdf_proc
label done, done1;
var a, b, c, i, j, k, l: integer; {all-purpose index}
    is_root: boolean; {|pdf_last_pages| is root of Pages tree?}
    is_names: boolean; {flag for name tree output: is it Names or Kids?}
    root, outlines, threads, names_tree, dests: integer;
    xref_offset_width, names_head, names_tail: integer;
@y
var k: integer; {all-purpose index}
@z

@x pdftex.web l.33445 - TeXEditor skip redundant close-time Finish when PDF already finalized in-process
    else begin
        @<Finish the PDF file@>;
@y
    else begin
        if texeditor_is_pdf_mode = 0 then
            texeditor_finish_pdf_proc;
@z

@x tex.ch l.4356 - more hyphenation initializations
  trie_root:=0; trie_c[0]:=si(0); trie_ptr:=0;
@y
  trie_root:=0; trie_c[0]:=si(0); trie_ptr:=0;
  hyph_root:=0; hyph_start:=0;
@z


@x tex.ch l.4381 - more arrays to xmallox
  param_base:=xmalloc_array(integer, font_max);

  font_ptr:=null_font; fmem_ptr:=7;
@y
param_base:=xmalloc_array(integer, font_max);

pdf_char_used:=xmalloc_array(char_used_array,font_max);
pdf_font_size:=xmalloc_array(scaled,font_max);
pdf_font_num:=xmalloc_array(integer,font_max);
pdf_font_map:=xmalloc_array(fm_entry_ptr,font_max);
pdf_font_type:=xmalloc_array(eight_bits,font_max);
pdf_font_attr:=xmalloc_array(str_number,font_max);
pdf_font_blink:=xmalloc_array(internal_font_number,font_max);
pdf_font_elink:=xmalloc_array(internal_font_number,font_max);
pdf_font_has_space_char:=xmalloc_array(boolean,font_max);
pdf_font_stretch:=xmalloc_array(integer,font_max);
pdf_font_shrink:=xmalloc_array(integer,font_max);
pdf_font_step:=xmalloc_array(integer,font_max);
pdf_font_expand_ratio:=xmalloc_array(integer,font_max);
pdf_font_auto_expand:=xmalloc_array(boolean,font_max);
pdf_font_lp_base:=xmalloc_array(integer,font_max);
pdf_font_rp_base:=xmalloc_array(integer,font_max);
pdf_font_ef_base:=xmalloc_array(integer,font_max);
pdf_font_kn_bs_base:=xmalloc_array(integer, font_max);
pdf_font_st_bs_base:=xmalloc_array(integer, font_max);
pdf_font_sh_bs_base:=xmalloc_array(integer, font_max);
pdf_font_kn_bc_base:=xmalloc_array(integer, font_max);
pdf_font_kn_ac_base:=xmalloc_array(integer, font_max);
vf_packet_base:=xmalloc_array(integer,font_max);
vf_default_font:=xmalloc_array(internal_font_number,font_max);
vf_local_font_num:=xmalloc_array(internal_font_number,font_max);
vf_e_fnts:=xmalloc_array(integer,font_max);
vf_i_fnts:=xmalloc_array(internal_font_number,font_max);
pdf_font_nobuiltin_tounicode:=xmalloc_array(boolean,font_max);

for font_k := font_base to font_max do begin
    for k := 0 to 31 do
        pdf_char_used[font_k, k] := 0;
    pdf_font_size[font_k] := 0;
    pdf_font_num[font_k] := 0;
    pdf_font_map[font_k] := 0;
    pdf_font_type[font_k] := new_font_type;
    pdf_font_attr[font_k] := "";
    pdf_font_blink[font_k] := null_font;
    pdf_font_elink[font_k] := null_font;
    pdf_font_has_space_char[font_k] := false;
    pdf_font_stretch[font_k] := null_font;
    pdf_font_shrink[font_k] := null_font;
    pdf_font_step[font_k] := 0;
    pdf_font_expand_ratio[font_k] := 0;
    pdf_font_auto_expand[font_k] := false;
    pdf_font_lp_base[font_k] := 0;
    pdf_font_rp_base[font_k] := 0;
    pdf_font_ef_base[font_k] := 0;
    pdf_font_kn_bs_base[font_k] := 0;
    pdf_font_st_bs_base[font_k] := 0;
    pdf_font_sh_bs_base[font_k] := 0;
    pdf_font_kn_bc_base[font_k] := 0;
    pdf_font_kn_ac_base[font_k] := 0;
    pdf_font_nobuiltin_tounicode[font_k] := false;
end;

font_ptr:=null_font; fmem_ptr:=7;
make_pdftex_banner;
@z

@x tex.ch l.4438 (do_extension) - i, j, q, r unused by TeX, needed by pdfTeX
var k:integer; {all-purpose integers}
@!p:pointer; {all-purpose pointers}
@y
var i,@!j,@!k:integer; {all-purpose integers}
@!p,@!q,@!r:pointer; {all-purpose pointers}
@z

@x etex.ch l.3182 -etex command line xswitch
@!init if (buffer[loc]="*")and(format_ident=" (INITEX)") then
@y
@!init if (etex_p or(buffer[loc]="*"))and(format_ident=" (INITEX)") then
@z

@x etex.ch l.3185 -etex command line switch
  incr(loc); eTeX_mode:=1; {enter extended mode}
@y
  if (buffer[loc]="*") then incr(loc);
  eTeX_mode:=1; {enter extended mode}
@z

@x etex.ch l.3224 -etex command line switch
@!eTeX_mode: 0..1; {identifies compatibility and extended mode}
@y
@!eTeX_mode: 0..1; {identifies compatibility and extended mode}
@!etex_p: boolean; {was the -etex option specified}
@z

@x etex.ch l.3302 - use pointer for array
@!eof_seen : array[1..max_in_open] of boolean; {has eof been seen?}
@y
@!eof_seen : ^boolean; {has eof been seen?}
@z

@x etex.ch l.4842 - use pointers for arrays
@!grp_stack : array[0..max_in_open] of save_pointer; {initial |cur_boundary|}
@!if_stack : array[0..max_in_open] of pointer; {initial |cond_ptr|}
@y
@!grp_stack : ^save_pointer; {initial |cur_boundary|}
@!if_stack : ^pointer; {initial |cond_ptr|}
@z

@x etex.ch l.6244 - hyphenation initializations done elsewhere
hyph_root:=0; hyph_start:=0;
@y
@z

@x tex.ch l.4858 - effective_char function needed earlier
replacement, but always existing character |font_bc[f]|.
@^inner loop@>

@<Declare additional functions for ML\TeX@>=
function effective_char(@!err_p:boolean;
@y
replacement, but always existing character |font_bc[f]|.
@^inner loop@>

@<Declare \eTeX\ procedures for sc...@>=
function effective_char(@!err_p:boolean;
@z

@x tex.ch l.4958 - pdftex character substitutions
@ The global variables for the code to substitute a virtual character
@y
@ \pdfTeX's |pdf_hlist_out| uses a similar, but slightly modified code
section of the (almost) same name.

@<(\pdfTeX) Output a substitution, |goto continue| if not possible@>=
  begin
  @<Get substitution information, check it, goto |found|
  if all is ok, otherwise goto |continue|@>;
found: @<Print character substitution tracing log@>;
  @<(\pdfTeX) Rebuild character using substitution information@>;
  end

@ The global variables for the code to substitute a virtual character
@z

@x tex.ch l.5071 - more pdftex substitution
@ Dumping ML\TeX-related material.  This is just the flag in the
@y
@ \pdfTeX's |pdf_hlist_out| uses a similar, but slightly modified code
section of the (almost) same name.

@<(\pdfTeX) Rebuild character using substitution information@>=
  base_x_height:=x_height(f);
  base_slant:=slant(f)/float_constant(65536);
@^real division@>
  accent_slant:=base_slant; {slant of accent character font}
  base_width:=char_width(f)(ib_c);
  base_height:=char_height(f)(height_depth(ib_c));
  accent_width:=char_width(f)(ia_c);
  accent_height:=char_height(f)(height_depth(ia_c));
  @/{compute necessary horizontal shift (don't forget slant)}@/
  delta:=round((base_width-accent_width)/float_constant(2)+
            base_height*base_slant-base_x_height*accent_slant);
@^real multiplication@>
@^real addition@>
  @/{1. For centering/horizontal shifting insert a kern node.}@/
  cur_h:=cur_h+delta;
  @/{2. Then insert the accent character possibly shifted up or down.}@/
  if ((base_height<>base_x_height) and (accent_height>0)) then
    begin {the accent must be shifted up or down}
    cur_v:=base_line+(base_x_height-base_height);
    output_one_char(accent_c);
    cur_v:=base_line;
    end
  else begin
    output_one_char(accent_c);
    end;
  cur_h:=cur_h+accent_width;
  @/{3. For centering/horizontal shifting insert another kern node.}@/
  cur_h:=cur_h+(-accent_width-delta);
  @/{4. Output the base character.}@/
  output_one_char(base_c);
  cur_h:=cur_h+base_width;

@ Dumping ML\TeX-related material.  This is just the flag in the
@z
