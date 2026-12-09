function test_glide()
%TEST_GLIDE  Glide: off by default, off is a step, on is a path through the commits.
%
%   Asked of the RENDER, like test_commit. A DC push source on a commit every 3 blocks steps 1 m
%   in one commit, and the question is how many blocks later the bus holds its final gains from
%   the first sample to the last. Off, that is 1: the block the commit reaches ramps to the new
%   place and the next one holds. On, the step is 62 m/s, under the 100 m/s jump line, so the
%   source glides for about one playout delay.

C = bwa.Const;
SR = 48000;
BLK = 256;

n_off  = blocksUntilLanded(C, SR, BLK, 0);
n_on   = blocksUntilLanded(C, SR, BLK, 1);
n_desc = blocksUntilLanded(C, SR, BLK, 2);
tcheck('glide off (the default): a step lands on the next block', n_off == 1, ...
       sprintf('%d blocks', n_off));
tcheck('setGlide(true): a 1 m step is a path of about one playout delay', ...
       n_on >= 3 && n_on <= 12, sprintf('%d blocks', n_on));
tcheck('source_apply with glide = true does what setGlide does', n_desc == n_on, ...
       sprintf('%d against %d blocks', n_desc, n_on));

d = bwa.sourcePreset(C.SRC_DEFAULT);
tcheck('a preset carries glide, off', isfield(d, 'glide') && ~d.glide);

e = bwa.Engine('profile', C.PROFILE_CAVE, 'sink', C.SINK_MANUAL, 'sample_rate', SR, ...
               'block_size', BLK);
c1 = onCleanup(@() e.close());
s = e.createSource();
g = bwa_mex('source_get_desc', e.handle(), s.handle);
tcheck('a new source reads glide off', ~g.glide);
s.setGlide(true);
g = bwa_mex('source_get_desc', e.handle(), s.handle);
tcheck('setGlide(true) reads back from the stored desc', g.glide);
bwa_mex('source_set_glide', e.handle(), s.handle, false);
g = bwa_mex('source_get_desc', e.handle(), s.handle);
tcheck('the raw subcommand turns it off again in the stored desc', ~g.glide);
end

function n = blocksUntilLanded(C, SR, BLK, how)
% how: 0 = nothing (the default), 1 = setGlide(true), 2 = source_apply with glide = true
e = bwa.Engine('profile', C.PROFILE_CAVE, 'sink', C.SINK_MANUAL, 'sample_rate', SR, ...
               'block_size', BLK);
c1 = onCleanup(@() e.close());
e.autocommit = false;
e.listener.setPose(0, 1.5, 0, 0, 0, 0, 1);
s = e.createPushSource();
if how == 1
    s.setGlide(true);
elseif how == 2
    d = bwa_mex('source_get_desc', e.handle(), s.handle);
    d.glide = true;
    bwa_mex('source_apply', e.handle(), s.handle, d);
end
s.setPos(-0.5, 1.5, 1);
e.commit();
e.start();

dc = single(0.25 * ones(BLK, 1));
stepAt = 180;
total = stepAt + 40;
blocks = cell(1, total);
for b = 0:total-1
    if b > 0 && mod(b, 3) == 0
        if b == stepAt
            s.setPos(0.5, 1.5, 1);
        end
        e.commit();
    end
    s.push(dc);
    blocks{b + 1} = e.render_block();
end
final = blocks{end};
n = -1;
if sum(abs(final(:))) < 1 || max(abs(blocks{stepAt}(:) - final(:))) < 1e-6
    return                      % silent, or the step moved nothing: not a landing
end
for b = stepAt:total-1
    if max(abs(blocks{b + 1}(:) - final(:))) < 1e-6
        n = b - stepAt;
        return
    end
end
end
